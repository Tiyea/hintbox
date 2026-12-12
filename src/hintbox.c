/*
 * hintbox.c — Vimium-style letter hints over any Wayland desktop.
 *
 * Press a Hyprland bind → letter hints overlay the screen → type the letter
 * of the target → the pointer warps there and clicks → done. Esc cancels.
 *
 * Clean-room implementation. Design lessons (not code) taken from studying
 * warpd's Wayland failure on Hyprland 0.56:
 *   - zwlr_virtual_pointer motion events are buffered until a frame event is
 *     sent; omitting the frame leaves the compositor never processing motion.
 *   - After a Wayland protocol error the display fd stays readable but every
 *     dispatch fails instantly; without an error check this becomes a 100% CPU
 *     spin. Every dispatch checks the display error and exits cleanly instead.
 *
 * Requirements (Hyprland ships all of these):
 *   zwlr_layer_shell_v1        — overlay surface for the hints
 *   zwlr_virtual_pointer_v1    — pointer warp + click (ydotoold uses it too)
 *   xdg_output                 — logical monitor geometry
 *
 * Build: see Makefile. Dependencies: wayland, libxkbcommon, cairo.
 *
 * License: MIT
 */

#define _GNU_SOURCE /* usleep */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdarg.h>
#include <time.h>
#include <math.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>

#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>
#include <cairo/cairo.h>
#include <glib.h>
#include <gio/gio.h>
#include <atspi/atspi.h>
#include <sys/ioctl.h>
#include <linux/input.h>

#include "layer-shell.h"
#include "virtual-pointer.h"
#include "xdg-output.h"

#define MAX_HINTS 256
#define HINT_W 26
#define HINT_H 18
#define HINT_GAP 2
#define HINT_INSET 2
#define FONT "sans-serif"
#define BG "#1f2430"       /* dark pill */
#define FG "#f3f4f6"       /* near-white text */
#define BORDER "#60a5fa"   /* modern blue accent */

/* ---------------- globals ---------------- */

static struct wl_display *dpy;
static struct wl_registry *registry;
static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct wl_seat *seat;
static struct wl_output *wl_output;          /* first output only (v1) */
static struct zwlr_layer_shell_v1 *layer_shell;
static struct zwlr_virtual_pointer_manager_v1 *vptr_mgr;
static struct zwlr_virtual_pointer_v1 *vptr;
static struct zxdg_output_manager_v1 *xdg_output_mgr;
static struct zxdg_output_v1 *xdg_output;
/* evdev replaces wl_keyboard — no wayland keyboard object needed */

static int32_t scr_w = 0, scr_h = 0;         /* logical size */
static int32_t out_x = 0, out_y = 0;         /* logical position */
static int got_geometry = 0;
static int registry_roundtrip_done = 0;

static struct wl_surface *hint_surface;
static struct zwlr_layer_surface_v1 *hint_layer;
static struct wl_buffer *hint_buffer;
static cairo_surface_t *hint_csfc;
static int hint_configured = 0;
static char type_buf[4];
static size_t type_len = 0;

static int kbd_fd = -1;

static int running = 1;
static int exit_code = 0;

/* AT-SPI: the accessible widget tree we hint over */
static GMainLoop *a11y_loop;

/* ---------------- helpers ---------------- */

/*
 * Always-on log: Hyprland discards a bind's stdout/stderr, so a launch from
 * the keybind is invisible otherwise. One line per interesting step.
 */
static FILE *logfile;

static void logf_(const char *fmt, ...)
{
	if (!logfile)
		logfile = fopen("/tmp/hintbox.log", "a");
	if (!logfile)
		return;

	/* timestamp so stale entries are obvious */
	char ts[32];
	struct timespec now;
	clock_gettime(CLOCK_REALTIME, &now);
	struct tm tm;
	localtime_r(&now.tv_sec, &tm);
	strftime(ts, sizeof ts, "%H:%M:%S", &tm);

	va_list ap;
	va_start(ap, fmt);
	fprintf(logfile, "[%s.%03ld] hintbox: ", ts, now.tv_nsec / 1000000);
	vfprintf(logfile, fmt, ap);
	fprintf(logfile, "\n");
	va_end(ap);
	fflush(logfile);
}

static void die(const char *msg)
{
	logf_("%s", msg);
	fprintf(stderr, "hintbox: %s\n", msg);
	exit(1);
}

/*
 * A protocol error poisons the display permanently: the fd stays readable but
 * every dispatch fails immediately. Without this check such a failure becomes
 * a 100% CPU spin (the exact failure mode that kills warpd on Hyprland).
 */
static void check_display(void)
{
	if (wl_display_get_error(dpy) != 0) {
		fprintf(stderr, "hintbox: wayland protocol error, exiting\n");
		exit(1);
	}
}

static void dispatch_roundtrip(void)
{
	wl_display_roundtrip(dpy);
	check_display();
}

/* ---------------- registry ---------------- */

static void registry_global(void *data, struct wl_registry *reg, uint32_t name,
			    const char *iface, uint32_t version)
{
	(void)data; (void)version;
	if (!strcmp(iface, "wl_compositor")) {
		compositor = wl_registry_bind(reg, name, &wl_compositor_interface, 4);
	} else if (!strcmp(iface, "wl_shm")) {
		shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
	} else if (!strcmp(iface, "wl_seat")) {
		seat = wl_registry_bind(reg, name, &wl_seat_interface, 7);
	} else if (!strcmp(iface, "wl_output") && !wl_output) {
		/* v1: first output only */
		wl_output = wl_registry_bind(reg, name, &wl_output_interface, 3);
	} else if (!strcmp(iface, "zwlr_layer_shell_v1")) {
		layer_shell = wl_registry_bind(reg, name,
					       &zwlr_layer_shell_v1_interface,
					       version < 4 ? version : 4);
	} else if (!strcmp(iface, "zwlr_virtual_pointer_manager_v1")) {
		vptr_mgr = wl_registry_bind(reg, name,
					    &zwlr_virtual_pointer_manager_v1_interface, 1);
	} else if (!strcmp(iface, "zxdg_output_manager_v1")) {
		xdg_output_mgr = wl_registry_bind(reg, name,
						  &zxdg_output_manager_v1_interface, 3);
	}
}

static void registry_global_remove(void *data, struct wl_registry *reg, uint32_t name)
{
	(void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener registry_listener = {
	.global = registry_global,
	.global_remove = registry_global_remove,
};

/* ---------------- output geometry (xdg_output) ---------------- */

static void xdg_output_logical_position(void *data, struct zxdg_output_v1 *o,
					int32_t x, int32_t y)
{
	(void)data; (void)o;
	out_x = x; out_y = y;
}

static void xdg_output_logical_size(void *data, struct zxdg_output_v1 *o,
				    int32_t w, int32_t h)
{
	(void)data; (void)o;
	scr_w = w; scr_h = h;
	got_geometry = 1;
}

static void xdg_output_done(void *data, struct zxdg_output_v1 *o) { (void)data; (void)o; }
static void xdg_output_name(void *data, struct zxdg_output_v1 *o, const char *n) { (void)data; (void)o; (void)n; }
static void xdg_output_desc(void *data, struct zxdg_output_v1 *o, const char *d) { (void)data; (void)o; (void)d; }

static const struct zxdg_output_v1_listener xdg_output_listener = {
	.logical_position = xdg_output_logical_position,
	.logical_size = xdg_output_logical_size,
	.done = xdg_output_done,
	.name = xdg_output_name,
	.description = xdg_output_desc,
};

/* ---------------- shm buffer for the hint overlay ---------------- */

static void shm_pool_buffer(int32_t w, int32_t h, cairo_surface_t **cairo_sfc,
			    struct wl_buffer **buf)
{
	const int stride = cairo_format_stride_for_width(CAIRO_FORMAT_ARGB32, w);
	const size_t size = (size_t)stride * h;
	char path[64];
	snprintf(path, sizeof path, "/hintbox-%d", getpid());

	int fd = shm_open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
	if (fd < 0)
		die("shm_open failed");
	shm_unlink(path); /* the fd keeps it alive */
	if (ftruncate(fd, size) < 0)
		die("ftruncate failed");

	void *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (data == MAP_FAILED)
		die("mmap failed");

	struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);
	*buf = wl_shm_pool_create_buffer(pool, 0, w, h, stride, WL_SHM_FORMAT_ARGB8888);
	wl_shm_pool_destroy(pool);
	close(fd);

	*cairo_sfc = cairo_image_surface_create_for_data(data, CAIRO_FORMAT_ARGB32,
							 w, h, stride);
}

static void hex_to_rgb(const char *hex, double *r, double *g, double *b)
{
	unsigned v;
	if (hex[0] == '#')
		hex++;
	sscanf(hex, "%06x", &v);
	*r = ((v >> 16) & 0xff) / 255.0;
	*g = ((v >> 8) & 0xff) / 255.0;
	*b = (v & 0xff) / 255.0;
}

/* ---------------- hints ---------------- */

/*
 * The layer-shell protocol forbids attaching a buffer before the first
 * configure event has been acked. So every layer surface here commits empty
 * first, waits for configure, acks it, and only then attaches its buffer.
 */
static void layer_configure(void *data, struct zwlr_layer_surface_v1 *ls,
			    uint32_t serial, uint32_t w, uint32_t h)
{
	(void)data; (void)w; (void)h;
	zwlr_layer_surface_v1_ack_configure(ls, serial);
	hint_configured = 1;
}

static void layer_closed(void *data, struct zwlr_layer_surface_v1 *ls)
{
	(void)data; (void)ls;
	running = 0;
}

static const struct zwlr_layer_surface_v1_listener layer_surface_listener = {
	.configure = layer_configure,
	.closed = layer_closed,
};

/* ---------------- AT-SPI: collect clickable elements ---------------- */

struct hint {
	AtspiAccessible *acc;                    /* owning element, or NULL */
	int x, y;                                /* badge position, surface-local */
	int target_x, target_y;                  /* click position, output-local */
	int elem_x, elem_y, elem_w, elem_h;      /* element rectangle, output-local */
	int visible;
	char label[3];
};

static struct hint hints[MAX_HINTS];
static size_t nr_hints = 0;

static int hint_visible(const struct hint *h)
{
	return h->visible && (type_len == 0 ||
		!strncmp(h->label, type_buf, type_len));
}

static int rects_overlap(int ax, int ay, int aw, int ah,
			 int bx, int by, int bw, int bh)
{
	return ax < bx + bw + HINT_GAP &&
	       ax + aw + HINT_GAP > bx &&
	       ay < by + bh + HINT_GAP &&
	       ay + ah + HINT_GAP > by;
}

/* Badge size: shrink to fit inside the element if it's smaller than the badge. */
static void badge_size(const struct hint *h, int *w, int *hh)
{
	*w = HINT_W;
	*hh = HINT_H;
	if (*w > h->elem_w - 2 * HINT_INSET) *w = h->elem_w - 2 * HINT_INSET;
	if (*hh > h->elem_h - 2 * HINT_INSET) *hh = h->elem_h - 2 * HINT_INSET;
	if (*w < 10) *w = 10;
	if (*hh < 10) *hh = 10;
}

/* Preferred badge anchor spots inside the element, in priority order. */
static const int ANCHORS[][2] = {
	{0,0},  /* top-left */
	{1,0},  /* top-right */
	{0,1},  /* bottom-left */
	{1,1},  /* bottom-right */
};

/*
 * Put each badge INSIDE its element's bounds (with a small inset) so it
 * visibly belongs to the button it activates. If overlapping other badges
 * inside a shared parent region, slide to the next corner. Never move the
 * badge outside the element for overlap avoidance.
 */
static void place_hints(void)
{
	for (size_t i = 0; i < nr_hints; i++) {
		struct hint *h = &hints[i];
		h->visible = 0;
		int bw, bh;
		badge_size(h, &bw, &bh);

		for (size_t a = 0; a < sizeof ANCHORS / sizeof ANCHORS[0] && !h->visible; a++) {
			int x, y;
			switch (ANCHORS[a][0]) {
			case 0: x = h->elem_x + HINT_INSET; break;
			case 1: x = h->elem_x + h->elem_w - bw - HINT_INSET; break;
			default: x = h->elem_x + HINT_INSET; break;
			}
			switch (ANCHORS[a][1]) {
			case 0: y = h->elem_y + HINT_INSET; break;
			case 1: y = h->elem_y + h->elem_h - bh - HINT_INSET; break;
			default: y = h->elem_y + HINT_INSET; break;
			}

			/* keep badge fully on-screen */
			if (x < 0) x = 0;
			if (y < 0) y = 0;
			if (x + bw > scr_w) x = scr_w - bw;
			if (y + bh > scr_h) y = scr_h - bh;

			int free = 1;
			for (size_t j = 0; j < i; j++) {
				if (!hints[j].visible) continue;
				int pw, ph;
				badge_size(&hints[j], &pw, &ph);
				if (rects_overlap(x, y, bw, bh,
						  hints[j].x, hints[j].y, pw, ph))
					free = 0;
			}
			if (free) {
				h->x = x;
				h->y = y;
				h->visible = 1;
				break;
			}
		}
		if (!h->visible)
			logf_("hiding overlapping hint target=%d,%d", h->target_x, h->target_y);
	}
}

static void rounded_rectangle(cairo_t *cr, double x, double y,
			      double w, double h, double radius)
{
	cairo_new_sub_path(cr);
	cairo_arc(cr, x + w - radius, y + radius, radius, -M_PI / 2, 0);
	cairo_arc(cr, x + w - radius, y + h - radius, radius, 0, M_PI / 2);
	cairo_arc(cr, x + radius, y + h - radius, radius, M_PI / 2, M_PI);
	cairo_arc(cr, x + radius, y + radius, radius, M_PI, 3 * M_PI / 2);
	cairo_close_path(cr);
}

static void paint_hints(struct hint *hs, size_t n)
{
	cairo_surface_flush(hint_csfc);
	cairo_t *cr = cairo_create(hint_csfc);
	cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
	cairo_set_source_rgba(cr, 0, 0, 0, 0);
	cairo_paint(cr);

	double br, bg, bb, fr, fg, fb, or_, og, ob;
	hex_to_rgb(BG, &br, &bg, &bb);
	hex_to_rgb(FG, &fr, &fg, &fb);
	hex_to_rgb(BORDER, &or_, &og, &ob);

	for (size_t i = 0; i < n; i++) {
		if (!hint_visible(&hs[i]))
			continue;

		int bw, bh;
		badge_size(&hs[i], &bw, &bh);

		/* shadow */
		rounded_rectangle(cr, hs[i].x + 1, hs[i].y + 1, bw, bh, 4);
		cairo_set_source_rgba(cr, 0, 0, 0, 0.4);
		cairo_fill(cr);

		/* badge */
		rounded_rectangle(cr, hs[i].x, hs[i].y, bw, bh, 4);
		cairo_set_source_rgba(cr, br, bg, bb, 0.92);
		cairo_fill_preserve(cr);
		cairo_set_line_width(cr, 1.0);
		cairo_set_source_rgba(cr, or_, og, ob, 0.9);
		cairo_stroke(cr);

		/* label — scale font to fit inside the badge */
		cairo_select_font_face(cr, FONT, CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
		cairo_set_font_size(cr, bh * 0.52);
		cairo_text_extents_t ext;
		cairo_text_extents(cr, hs[i].label, &ext);
		cairo_set_source_rgba(cr, fr, fg, fb, 1.0);
		cairo_move_to(cr, hs[i].x + (bw - ext.width) / 2 - ext.x_bearing,
			      hs[i].y + (bh - ext.height) / 2 - ext.y_bearing);
		cairo_show_text(cr, hs[i].label);
	}
	cairo_destroy(cr);
	cairo_surface_flush(hint_csfc);
}

static void redraw_hints(void)
{
	if (!hint_surface || !hint_csfc)
		return;
	paint_hints(hints, nr_hints);
	wl_surface_damage_buffer(hint_surface, 0, 0, scr_w, scr_h);
	wl_surface_attach(hint_surface, hint_buffer, 0, 0);
	wl_surface_commit(hint_surface);
	wl_display_flush(dpy);
	logf_("redraw: prefix='%.*s'", (int)type_len, type_buf);
}

static void draw_hints(struct hint *hs, size_t n)
{
	(void)hs; (void)n;
	shm_pool_buffer(scr_w, scr_h, &hint_csfc, &hint_buffer);

	hint_surface = wl_compositor_create_surface(compositor);
	/* Drawing + keyboard only; pointer fallback clicks pass through. */
	struct wl_region *input_region = wl_compositor_create_region(compositor);
	wl_surface_set_input_region(hint_surface, input_region);
	wl_region_destroy(input_region);

	hint_layer = zwlr_layer_shell_v1_get_layer_surface(layer_shell, hint_surface,
							   wl_output,
							   ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY,
							   "hintbox");
	zwlr_layer_surface_v1_set_size(hint_layer, 0, 0);
	zwlr_layer_surface_v1_set_anchor(hint_layer,
						 ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
						 ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
						 ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
						 ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
	zwlr_layer_surface_v1_set_exclusive_zone(hint_layer, -1);
	/*
	 * No keyboard interactivity at all — the overlay is draw-only.
	 * Keys come from the grabbed /dev/input device instead, so open
	 * popups and menus keep their focus and never dismiss.
	 */
	zwlr_layer_surface_v1_set_keyboard_interactivity(
		hint_layer, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
	zwlr_layer_surface_v1_add_listener(hint_layer, &layer_surface_listener, NULL);
	wl_surface_commit(hint_surface);

	hint_configured = 0;
	while (!hint_configured) {
		wl_display_flush(dpy);
		if (wl_display_dispatch(dpy) < 0)
			die("dispatch failed waiting for configure");
		check_display();
	}
	paint_hints(hints, nr_hints);
	wl_surface_attach(hint_surface, hint_buffer, 0, 0);
	wl_surface_commit(hint_surface);
}
/*
 * Which window is focused? The hintbox-focused-pids helper (hyprctl clients
 * -j parsed properly) prints "<pid>\t<class>\t<x>\t<y>\t<w>\t<h>" for the
 * focused window. pid 0 when unknown.
 *
 * The class is kept too: Chromium registers its AT-SPI app with a child
 * process's pid (the zygote), so pid matching alone rejects the focused
 * browser; the class name ("brave-browser" vs AT-SPI name "Brave") is the
 * reliable match.
 */
static pid_t focus_pid = 0;
static char focus_class[128];
static int win_x = 0, win_y = 0;         /* focused window position (from Hyprland) */
static int win_w = 0, win_h = 0;         /* focused window size (from Hyprland) */

/*
 * Locate the focused-window helper next to our own binary, so the project is
 * self-contained and shippable. Falls back to $PATH resolution (popen runs
 * through a shell) if no sibling helper exists.
 */
static const char *focused_helper_path(void)
{
	static char path[4096];
	ssize_t n = readlink("/proc/self/exe", path, sizeof path - 1);
	if (n > 0) {
		path[n] = 0;
		char *slash = strrchr(path, '/');
		if (slash) {
			strcpy(slash + 1, "hintbox-focused-pids");
			if (access(path, X_OK) == 0)
				return path;
		}
	}
	return "hintbox-focused-pids";
}

static void get_focused_window(void)
{
	focus_pid = 0;
	focus_class[0] = 0;
	win_x = win_y = win_w = win_h = 0;

	char cmd[4200];
	snprintf(cmd, sizeof cmd, "%s 2>/dev/null", focused_helper_path());
	FILE *p = popen(cmd, "r");
	if (!p)
		return;
	char buf[256];
	size_t n = fread(buf, 1, sizeof buf - 1, p);
	pclose(p);
	buf[n] = 0;

	/* format: pid \t class \t x \t y \t w \t h */
	char *fields[6] = {0};
	char *line = buf;
	for (int i = 0; i < 6; i++) {
		fields[i] = line;
		char *t = strchr(line, i < 5 ? '\t' : '\n');
		if (!t) {
			if (i < 5)
				return;
			break;
		}
		*t = 0;
		line = t + 1;
	}
	focus_pid = (pid_t)atoi(fields[0]);
	snprintf(focus_class, sizeof focus_class, "%s", fields[1] ? fields[1] : "");
	win_x = atoi(fields[2]);
	win_y = atoi(fields[3]);
	win_w = atoi(fields[4]);
	win_h = atoi(fields[5]);
}

/* case-insensitive substring match: "brave-browser" matches "Brave" */
static int name_matches(const char *app_name)
{
	if (!focus_class[0] || !app_name || !app_name[0])
		return 0;
	char a[128], b[128];
	snprintf(a, sizeof a, "%s", focus_class);
	snprintf(b, sizeof b, "%s", app_name);
	for (char *s = a; *s; s++) *s = (char)tolower(*s);
	for (char *s = b; *s; s++) *s = (char)tolower(*s);
	return strstr(a, b) != NULL || strstr(b, a) != NULL;
}
/*
 * Roles whose elements a click lands on. Everything else (panels, fillers,
 * labels, unknown) is skipped — this is what makes hints land on real
 * clickables instead of an arbitrary screen grid.
 */
static int is_clickable_role(AtspiRole role)
{
	switch (role) {
	case ATSPI_ROLE_BUTTON:
	case ATSPI_ROLE_CHECK_BOX:
	case ATSPI_ROLE_RADIO_BUTTON:
	case ATSPI_ROLE_LINK:
	case ATSPI_ROLE_MENU:
	case ATSPI_ROLE_MENU_ITEM:
	case ATSPI_ROLE_CHECK_MENU_ITEM:
	case ATSPI_ROLE_RADIO_MENU_ITEM:
	case ATSPI_ROLE_PAGE_TAB:
	case ATSPI_ROLE_COMBO_BOX:
	case ATSPI_ROLE_ENTRY:
	case ATSPI_ROLE_TEXT:
	case ATSPI_ROLE_SLIDER:
	case ATSPI_ROLE_SPIN_BUTTON:
	case ATSPI_ROLE_SWITCH:
	case ATSPI_ROLE_LIST_ITEM:
	case ATSPI_ROLE_TREE_ITEM:
	case ATSPI_ROLE_ICON:
	case ATSPI_ROLE_TABLE_CELL:
	case ATSPI_ROLE_SCROLL_BAR:
		return 1;
	default:
		return 0;
	}
}

static void add_hint(AtspiAccessible *acc, int elem_x, int elem_y,
		       int elem_w, int elem_h, int target_x, int target_y)
{
	if (nr_hints >= MAX_HINTS)
		return;
	struct hint *h = &hints[nr_hints++];
	h->acc = g_object_ref(acc);
	h->x = elem_x;
	h->y = elem_y;
	h->target_x = target_x;
	h->target_y = target_y;
	h->elem_x = elem_x;
	h->elem_y = elem_y;
	h->elem_w = elem_w;
	h->elem_h = elem_h;
	h->visible = 0;
	h->label[0] = 0;
}

static int rect_visible(AtspiRect *r)
{
	return r->width >= 8 && r->height >= 8 &&
	       r->x + r->width > out_x && r->x < out_x + scr_w &&
	       r->y + r->height > out_y && r->y < out_y + scr_h;
}

static void walk(AtspiAccessible *node, int depth)
{
	if (!node || nr_hints >= MAX_HINTS || depth > 25)
		return;

	GError *err = NULL;
	AtspiRole role = atspi_accessible_get_role(node, &err);
	if (err) {
		g_error_free(err);
		return;
	}

	/*
	 * SHOWING gates whether THIS node is hintable, but never whether we
	 * descend: application/desktop nodes don't carry SHOWING themselves,
	 * and returning early on them would miss the whole tree (the bug that
	 * collected 0 hints).
	 */
	AtspiStateSet *st = atspi_accessible_get_state_set(node);
	gboolean showing = st && atspi_state_set_contains(st, ATSPI_STATE_SHOWING);
	gboolean enabled = st && atspi_state_set_contains(st, ATSPI_STATE_ENABLED);
	if (st)
		g_object_unref(st);

	/*
	 * focus filter: hint ONLY the focused app. Done at the APPLICATION
	 * level (desktop's children), not per-node: node names are widget
	 * names (a PDF title, a tab label), not app names — matching them
	 * rejects everything (the bug that gave okular 0 hints). Chromium's
	 * renderer children also carry different pids than the registered
	 * app, so per-node pid checks break too.
	 */
	if (focus_pid && role == ATSPI_ROLE_APPLICATION) {
		guint app_pid = atspi_accessible_get_process_id(node, NULL);
		gchar *app_name = atspi_accessible_get_name(node, NULL);
		gboolean focused_pid_match = app_pid &&
			app_pid == (guint)focus_pid;
		gboolean focused_name_match = name_matches(app_name);
		if (!focused_pid_match && !focused_name_match) {
			if (!app_pid)
				logf_("skipping AT-SPI app '%s' with unknown pid (focused app '%s' pid=%d)",
				      app_name ? app_name : "<unnamed>", focus_class,
				      focus_pid);
			g_free(app_name);
			return; /* unknown or non-focused app: skip its whole tree */
		}
		g_free(app_name);
	}

	if (is_clickable_role(role) && showing &&
	    ((role != ATSPI_ROLE_ENTRY && role != ATSPI_ROLE_TEXT &&
	      role != ATSPI_ROLE_PASSWORD_TEXT) || enabled)) {
		AtspiComponent *comp = ATSPI_COMPONENT(node);
		if (G_IS_OBJECT(comp)) {
			AtspiRect *r = atspi_component_get_extents(
				comp, ATSPI_COORD_TYPE_SCREEN, &err);
			if (!err && r && rect_visible(r)) {
				/*
				 * AT-SPI reports element rects relative to the
				 * *window*, not the screen. Add the window's
				 * Hyprland position to get output-local coords.
				 */
				int ex = win_x + r->x - out_x;
				int ey = win_y + r->y - out_y;
				int ew = r->width;
				int eh = r->height;

				/*
				 * AT-SPI's SHOWING state ignores workspaces and
				 * occlusion, so it can claim an element on a
				 * hidden workspace is visible. Clip everything
				 * to the focused window's rect: a hint that
				 * lands outside it belongs to another window
				 * (or another workspace's copy of this app) and
				 * must be dropped.
				 */
				if (win_w > 0 && win_h > 0) {
					int wx0 = win_x - out_x, wy0 = win_y - out_y;
					if (ex < wx0 || ey < wy0 ||
					    ex + ew > wx0 + win_w ||
					    ey + eh > wy0 + win_h) {
						g_boxed_free(ATSPI_TYPE_RECT, r);
						g_clear_error(&err);
						goto descend;
					}
				}

				add_hint(node, ex, ey, ew, eh,
					 ex + ew / 2, ey + eh / 2);
			}
			if (err)
				g_error_free(err);
			if (r)
				g_boxed_free(ATSPI_TYPE_RECT, r);
		}
	}

descend:;
	gint n = atspi_accessible_get_child_count(node, &err);
	if (err) {
		g_error_free(err);
		return;
	}
	for (gint i = 0; i < n && nr_hints < MAX_HINTS; i++) {
		AtspiAccessible *child =
			atspi_accessible_get_child_at_index(node, i, &err);
		if (err) {
			g_error_free(err);
			err = NULL;
			continue;
		}
		walk(child, depth + 1);
		g_object_unref(child);
	}
}

/*
 * Two letters, row-major over the char set: aa ab ac … ae ba … — same
 * distribution as Vimium's home-row-adjacent set.
 */
static const char HINT_CHARS[] = "sadfjklewcmpghioqrutynz";

static void assign_labels(void)
{
	const int nc = (int)strlen(HINT_CHARS);
	for (size_t i = 0; i < nr_hints; i++) {
		hints[i].label[0] = HINT_CHARS[i / nc];
		hints[i].label[1] = HINT_CHARS[i % nc];
		hints[i].label[2] = 0;
	}
}

/* ---------------- keyboard grab + input ---------------- */

/* evdev replaces the wl_keyboard grab flag — keys come from /dev/input */

/* ---------------- evdev keyboard input ---------------- */

/*
 * Read keys directly from the kernel input device with EVIOCGRAB, so the
 * overlay surface doesn't need keyboard focus and the app's menus stay open.
 */
static int find_keyboard(void)
{
	for (int n = 0; n < 32; n++) {
		char path[64];
		snprintf(path, sizeof path, "/dev/input/event%d", n);
		int fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC); /* EVIOCGRAB needs write */
		if (fd < 0)
			continue;
		unsigned long bits[4] = {0};
		int rc = ioctl(fd, EVIOCGBIT(EV_KEY, sizeof bits), bits);
		if (rc > 0) {
			/* keyboard if it reports KEY_A through KEY_Z */
			int ka = !!(bits[KEY_A / 64] & (1UL << (KEY_A % 64)));
			int kz = !!(bits[KEY_Z / 64] & (1UL << (KEY_Z % 64)));
			if (ka && kz) {
				/*
				 * Try to grab the device exclusively. The real
				 * keyboard is often already grabbed by keyd —
				 * its virtual keyboard (event20+) is usually free
				 * and forwards every key event the same way.
				 */
				if (ioctl(fd, EVIOCGRAB, 1) == 0) {
					char name[128] = {0};
					ioctl(fd, EVIOCGNAME(sizeof name), name);
					logf_("grabbed keyboard: %s (%s)", name[0]?name:"?", path);
					return fd;
				}
				logf_("kbd %s: EVIOCGRAB busy, trying next", path);
			}
		}
		close(fd);
	}
	return -1;
}

/* evdev code → ASCII for our hint letters. */
static char evdev_to_char(int code)
{
	static const char map[] = {
		[KEY_A]='a', [KEY_B]='b', [KEY_C]='c', [KEY_D]='d', [KEY_E]='e',
		[KEY_F]='f', [KEY_G]='g', [KEY_H]='h', [KEY_I]='i', [KEY_J]='j',
		[KEY_K]='k', [KEY_L]='l', [KEY_M]='m', [KEY_N]='n', [KEY_O]='o',
		[KEY_P]='p', [KEY_Q]='q', [KEY_R]='r', [KEY_S]='s', [KEY_T]='t',
		[KEY_U]='u', [KEY_V]='v', [KEY_W]='w', [KEY_X]='x', [KEY_Y]='y',
		[KEY_Z]='z',
	};
	if (code >= 0 && code < (int)(sizeof map / sizeof map[0]) && map[code])
		return map[code];
	return 0;
}

static void handle_key_event(struct input_event *ev)
{
	if (ev->type != EV_KEY || ev->value != 1) /* presses only */
		return;
	if (ev->code == KEY_ESC) {
		running = 0;
		return;
	}
	if (ev->code == KEY_BACKSPACE) {
		if (type_len > 0) {
			type_buf[--type_len] = 0;
			redraw_hints();
		}
		return;
	}
	char c = evdev_to_char(ev->code);
	if (!c)
		return;
	logf_("key: '%c' evcode=%d", c, ev->code);

	if (type_len == 0) {
		gboolean starts = FALSE;
		for (size_t i = 0; i < nr_hints; i++)
			if (hints[i].visible && hints[i].label[0] == c)
				starts = TRUE;
		if (!starts)
			return;
	}
	if (type_len < 2) {
		type_buf[type_len++] = c;
		type_buf[type_len] = 0;
		redraw_hints();
	}
}

/* ---------------- pointer warp + click ---------------- */

static void warp_and_click(int x, int y)
{
	/*
	 * CRITICAL: motion events are buffered by the compositor until a frame
	 * event arrives. warpd's discovery loop omitted the frame on Hyprland and
	 * never moved. We always pair motion with frame, and pair button presses
	 * with a small delay so apps see a real press/release cycle.
	 */
	zwlr_virtual_pointer_v1_motion_absolute(vptr, 0,
						wl_fixed_from_int(out_x + x),
						wl_fixed_from_int(out_y + y),
						wl_fixed_from_int(scr_w - 1),
						wl_fixed_from_int(scr_h - 1));
	zwlr_virtual_pointer_v1_frame(vptr);
	wl_display_flush(dpy);

	/* let the compositor land the pointer before clicking */
	usleep(50 * 1000);

	zwlr_virtual_pointer_v1_button(vptr, 0, 272, 1); /* BTN_LEFT down */
	zwlr_virtual_pointer_v1_frame(vptr);
	wl_display_flush(dpy);
	usleep(30 * 1000);
	zwlr_virtual_pointer_v1_button(vptr, 0, 272, 0); /* BTN_LEFT up */
	zwlr_virtual_pointer_v1_frame(vptr);
	wl_display_flush(dpy);
}

/* ---------------- hint selection state machine ---------------- */

static void match_and_act(void)
{
	if (type_len < 2)
		return; /* need both letters */

	for (size_t i = 0; i < nr_hints; i++) {
		if (hints[i].acc &&
		    strcmp(type_buf, hints[i].label) == 0) {
			GError *err = NULL;
			AtspiAction *act = ATSPI_ACTION(hints[i].acc);
			gint nactions = atspi_action_get_n_actions(act, &err);
			if (!err && nactions > 0) {
				gchar *target_name = atspi_accessible_get_name(
					hints[i].acc, NULL);
				gchar *action_name = atspi_action_get_name(act, 0, NULL);
				/* Invoke the accessible action directly when it succeeds. */
				gboolean invoked = atspi_action_do_action(act, 0, &err);
				if (invoked && !err) {
					logf_("matched %s: AT-SPI action '%s' invoked on '%s'",
					      type_buf,
					      action_name ? action_name : "<unnamed>",
					      target_name ? target_name : "<unnamed>");
					g_free(action_name);
					g_free(target_name);
					running = 0;
					return;
				}
				logf_("matched %s: AT-SPI action '%s' on '%s' was not invoked; falling back to pointer click",
				      type_buf,
				      action_name ? action_name : "<unnamed>",
				      target_name ? target_name : "<unnamed>");
				g_free(action_name);
				g_free(target_name);
			}
			if (err)
				g_clear_error(&err);
		}
		if (strcmp(hints[i].label, type_buf) == 0) {
			/* fallback: pass-through overlay, then warp + click the target center */
			logf_("matched %s: pointer click at %d,%d", type_buf,
			      hints[i].target_x, hints[i].target_y);
			warp_and_click(hints[i].target_x, hints[i].target_y);
			running = 0;
			return;
		}
	}
	/* no match: reset and keep going */
	type_len = 0;
	type_buf[0] = 0;
}

/* ---------------- teardown ---------------- */

static void cleanup(void)
{
	/* release the evdev grab so the app's keyboard works again */
	if (kbd_fd >= 0) {
		ioctl(kbd_fd, EVIOCGRAB, 0);
		close(kbd_fd);
		kbd_fd = -1;
	}
	for (size_t i = 0; i < nr_hints; i++)
		if (hints[i].acc)
			g_object_unref(hints[i].acc);
	if (hint_layer)
		zwlr_layer_surface_v1_destroy(hint_layer);
	if (hint_surface)
		wl_surface_destroy(hint_surface);
	if (vptr)
		zwlr_virtual_pointer_v1_destroy(vptr);
	wl_display_flush(dpy);
	wl_display_disconnect(dpy);
	if (a11y_loop)
		g_main_loop_unref(a11y_loop);
	atspi_exit();
}

/*
 * Hyprland ships no accessibility daemon, so nothing flips the AT-SPI master
 * switch org.a11y.Status.IsEnabled (on GNOME, gsd-a11y-settings sets it from
 * the toolkit-accessibility gsetting). While it is false, every app's bridge
 * registers only an empty stub root (ChildCount 0) and exposes no widget
 * tree, so hintbox collects 0 hints on every app. Turn the switch on
 * ourselves before walking — this is what Orca and accerciser do.
 */
static void enable_a11y(void)
{
	GError *err = NULL;
	GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &err);
	if (!bus) {
		logf_("cannot open session bus to enable a11y: %s",
		      err ? err->message : "unknown");
		if (err)
			g_error_free(err);
		return;
	}

	const char *props[] = { "IsEnabled", "ScreenReaderEnabled" };
	for (size_t i = 0; i < sizeof props / sizeof props[0]; i++) {
		GVariant *r = g_dbus_connection_call_sync(bus,
			"org.a11y.Bus", "/org/a11y/bus",
			"org.freedesktop.DBus.Properties", "Set",
			g_variant_new("(ssv)", "org.a11y.Status", props[i],
				      g_variant_new_boolean(TRUE)),
			NULL, G_DBUS_CALL_FLAGS_NONE, 1000, NULL, &err);
		if (r) {
			g_variant_unref(r);
			logf_("enabled org.a11y.Status.%s", props[i]);
		} else {
			/* ScreenReaderEnabled may be absent on some stacks */
			logf_("set org.a11y.Status.%s failed: %s", props[i],
			      err ? err->message : "unknown");
			if (err) {
				g_error_free(err);
				err = NULL;
			}
		}
	}
	g_object_unref(bus);
}

/* ---------------- main ---------------- */

int main(void)
{
	/* AT-SPI needs a GLib main loop context for its D-Bus traffic */
	atspi_init();
	enable_a11y();
	a11y_loop = g_main_loop_new(NULL, FALSE);

	dpy = wl_display_connect(NULL);
	if (!dpy)
		die("cannot connect to wayland display");

	registry = wl_display_get_registry(dpy);
	wl_registry_add_listener(registry, &registry_listener, NULL);

	/* Round 1: bind globals */
	dispatch_roundtrip();
	registry_roundtrip_done = 1;

#ifdef HINTBOX_DEBUG
	fprintf(stderr, "hintbox: compositor=%p shm=%p seat=%p layer_shell=%p vptr_mgr=%p xdg_output_mgr=%p\n",
		(void *)compositor, (void *)shm, (void *)seat, (void *)layer_shell,
		(void *)vptr_mgr, (void *)xdg_output_mgr);
#endif

	if (!compositor || !shm || !seat || !layer_shell || !vptr_mgr)
		die("missing wayland globals (need compositor, shm, seat, zwlr_layer_shell_v1, zwlr_virtual_pointer_manager_v1)");

	/* virtual pointer */
	vptr = zwlr_virtual_pointer_manager_v1_create_virtual_pointer(vptr_mgr, seat);

	/* output geometry */
	if (wl_output) {
		xdg_output = zxdg_output_manager_v1_get_xdg_output(xdg_output_mgr, wl_output);
		zxdg_output_v1_add_listener(xdg_output, &xdg_output_listener, NULL);
	} else {
		die("no output found");
	}

	/* Round 2: receive geometry only (keymap is unused now) */
	dispatch_roundtrip();
	if (!got_geometry)
		die("did not receive output geometry");

	/*
	 * Only hint the app that currently owns the focused window, so the
	 * keybind is usable from any context (no hints over other apps).
	 * Terminal-focused is the honest case: terminals expose no a11y tree,
	 * so 0 hints is the correct answer — hintbox exits with the message
	 * below. No fallback to the previous window: the user asked for the
	 * app they're focusing on, not the one they just left.
	 */
	get_focused_window();
	logf_("focused pid=%d class='%s' window=%d,%d %dx%d (focus filter %s)",
	      focus_pid, focus_class, win_x, win_y, win_w, win_h,
	      focus_pid ? "active" : "INACTIVE - hinting everything");

	/*
	 * AT-SPI trees populate lazily: an app that just opened (or was just
	 * focused) may not have exposed its window yet. Poll briefly before
	 * giving up so launching hintbox right after opening a window works.
	 */
	nr_hints = 0;
	AtspiAccessible *desktop = atspi_get_desktop(0);
	if (!desktop)
		die("cannot reach AT-SPI desktop (is the a11y bus running?)");

	walk(desktop, 0);
	logf_("walk #1 done: %zu hints", nr_hints);
	pid_t known_focus = focus_pid;
	char known_class[128];
	snprintf(known_class, sizeof known_class, "%s", focus_class);
	int known_x = win_x, known_y = win_y, known_w = win_w, known_h = win_h;
	for (int tries = 0; nr_hints == 0 && tries < 15; tries++) {
		usleep(100 * 1000);
		get_focused_window(); /* focus may land late */
		if (!focus_pid) {
			/* hyprctl hiccup: keep the last known focus, never unfilter */
			focus_pid = known_focus;
			snprintf(focus_class, sizeof focus_class, "%s", known_class);
			win_x = known_x; win_y = known_y;
			win_w = known_w; win_h = known_h;
		}
		walk(desktop, 0);
	}
	assign_labels();
	place_hints();

	logf_("%zu hints collected", nr_hints);

#ifdef HINTBOX_DEBUG
	fprintf(stderr, "hintbox: %zu hints collected\n", nr_hints);
#endif

	if (nr_hints == 0)
		die("no clickable elements found (apps that expose no a11y tree - like terminals - can't be hinted)");

	draw_hints(hints, nr_hints);
	wl_display_flush(dpy);
	logf_("overlay drawn (%dx%d at %d,%d), evdev keyboard active", scr_w, scr_h, out_x, out_y);

	/*
	 * Keyboard: evdev gives us every press without a focused surface.
	 * EVIOCGRAB on the real device is set up lazily here so the menu can
	 * close cleanly before we steal its keyboard.
	 */
	/* find_keyboard() already EVIOCGRABs the device it returns. */
	kbd_fd = find_keyboard();
	if (kbd_fd < 0)
		die("cannot open a keyboard device for evdev grab");

	/* process events until a hint completes or Esc */
	struct pollfd pfds[2] = {
		{ .fd = wl_display_get_fd(dpy), .events = POLLIN },
		{ .fd = kbd_fd,                   .events = POLLIN },
	};
	while (running) {
		check_display();
		if (!running) break;
		match_and_act();
		if (!running) break;

		wl_display_flush(dpy);
		int r = poll(pfds, 2, 200);
		if (r < 0) {
			if (errno == EINTR) continue;
			die("poll failed");
		}
		if (pfds[1].revents & POLLIN) {
			struct input_event ev;
			while (read(kbd_fd, &ev, sizeof ev) == sizeof ev)
				handle_key_event(&ev);
		}
		if (pfds[0].revents & POLLIN) {
			check_display();
			wl_display_dispatch(dpy);
		}
	}

	cleanup();
	return exit_code;
}
