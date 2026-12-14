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
#include <glob.h>
#include <signal.h>
#include <sys/file.h>

#include <wayland-client.h>
#include <cairo/cairo.h>
#include <glib.h>
#include <gio/gio.h>
#include <atspi/atspi.h>
#include <sys/ioctl.h>
#include <linux/input.h>

#include "layer-shell.h"
#include "virtual-pointer.h"
#include "xdg-output.h"
#include "pointer_mode.h"
#include "hint_selection.h"
#include "lock-notify.h"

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
static uint32_t first_output_name;
static unsigned output_count;
static struct hyprland_lock_notifier_v1 *lock_notifier;
static struct hyprland_lock_notification_v1 *lock_notification;
static enum { HINT_CLICK, POINTER, HINT_MOVE } mode = HINT_CLICK;
static struct pointer_mode pointer;
static int lock_fd = -1;
static volatile sig_atomic_t stop_requested;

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

/* Debug logging is opt-in. Never retain typed keys or control text. */
static void logf_(const char *fmt, ...)
{
	if (!getenv("HINTBOX_DEBUG"))
		return;
	va_list ap;
	va_start(ap, fmt);
	fputs("hintbox: ", stderr);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
}

static uint64_t monotonic_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static void request_stop(int sig)
{
	(void)sig;
	stop_requested = 1;
}

static void die(const char *msg);

static void setup_modal_session(void)
{
	const char *runtime = getenv("XDG_RUNTIME_DIR");
	if (!runtime || runtime[0] != '/')
		die("need a private XDG_RUNTIME_DIR");
	g_autofree char *path = g_build_filename(runtime, "hintbox.lock", NULL);
	lock_fd = open(path, O_CREAT | O_NOFOLLOW | O_CLOEXEC | O_RDWR, 0600);
	if (lock_fd < 0 || flock(lock_fd, LOCK_EX | LOCK_NB) < 0)
		die("another Hintbox mode is active, or cannot open the session lock");
	const struct sigaction action = { .sa_handler = request_stop };
	if (sigaction(SIGTERM, &action, NULL) < 0 ||
	    sigaction(SIGINT, &action, NULL) < 0 ||
	    sigaction(SIGHUP, &action, NULL) < 0)
		die("cannot set signal handlers");
}

static void die(const char *msg)
{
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
	(void)data;
	if (!strcmp(iface, "hyprland_lock_notifier_v1")) {
		lock_notifier = wl_registry_bind(reg, name, &hyprland_lock_notifier_v1_interface, 1);
	} else if (!strcmp(iface, "wl_compositor") && mode != POINTER) {
		compositor = wl_registry_bind(reg, name, &wl_compositor_interface, version < 4 ? version : 4);
	} else if (!strcmp(iface, "wl_shm") && mode != POINTER) {
		shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
	} else if (!strcmp(iface, "wl_seat")) {
		seat = wl_registry_bind(reg, name, &wl_seat_interface, version < 7 ? version : 7);
	} else if (!strcmp(iface, "wl_output") && mode != POINTER) {
		output_count++;
		if (!wl_output) {
			first_output_name = name;
			wl_output = wl_registry_bind(reg, name, &wl_output_interface,
						     version < 3 ? version : 3);
		}
	} else if (!strcmp(iface, "zwlr_layer_shell_v1") && mode != POINTER) {
		layer_shell = wl_registry_bind(reg, name,
					       &zwlr_layer_shell_v1_interface,
					       version < 4 ? version : 4);
	} else if (!strcmp(iface, "zwlr_virtual_pointer_manager_v1")) {
		vptr_mgr = wl_registry_bind(reg, name,
					    &zwlr_virtual_pointer_manager_v1_interface, version < 2 ? version : 2);
	} else if (!strcmp(iface, "zxdg_output_manager_v1") && mode != POINTER) {
		xdg_output_mgr = wl_registry_bind(reg, name,
						  &zxdg_output_manager_v1_interface, version < 3 ? version : 3);
	}
}

static void registry_global_remove(void *data, struct wl_registry *reg, uint32_t name)
{
	(void)data; (void)reg;
	if (first_output_name && name == first_output_name)
		running = 0;
}

static const struct wl_registry_listener registry_listener = {
	.global = registry_global,
	.global_remove = registry_global_remove,
};

static void session_locked(void *data, struct hyprland_lock_notification_v1 *notify)
{
	(void)data; (void)notify;
	running = 0;
}

static void session_unlocked(void *data, struct hyprland_lock_notification_v1 *notify)
{
	(void)data; (void)notify;
	/* An old grab never resumes when unlocking. */
}

static const struct hyprland_lock_notification_v1_listener lock_listener = {
	.locked = session_locked,
	.unlocked = session_unlocked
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
	return hint_matches(h->visible, h->label, type_buf, type_len);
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
	wl_surface_damage(hint_surface, 0, 0, scr_w, scr_h);
	wl_surface_attach(hint_surface, hint_buffer, 0, 0);
	wl_surface_commit(hint_surface);
	wl_display_flush(dpy);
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
		struct pollfd fd = { .fd = wl_display_get_fd(dpy), .events = POLLIN };
		wl_display_flush(dpy);
		if (!running || stop_requested || poll(&fd, 1, 1500) <= 0 ||
		    wl_display_dispatch(dpy) < 0)
			die("layer-shell did not configure the hint overlay");
		check_display();
	}
	paint_hints(hints, nr_hints);
	wl_surface_attach(hint_surface, hint_buffer, 0, 0);
	wl_surface_commit(hint_surface);
}
/* Hint mode alone talks to Hyprland and AT-SPI. The helper is an argv
 * invocation, not a shell command; renamed build paths can contain spaces. */
struct focused_window {
	pid_t pid;
	char name[128], address[48];
	int x, y, w, h;
};

static pid_t focus_pid;
static char focus_class[128], focus_address[48];
static int win_x, win_y, win_w, win_h;

static gchar *focused_helper_path(void)
{
	g_autofree gchar *exe = g_file_read_link("/proc/self/exe", NULL);
	if (exe) {
		g_autofree gchar *dir = g_path_get_dirname(exe);
		gchar *path = g_build_filename(dir, "hintbox-focused-pids", NULL);
		if (g_file_test(path, G_FILE_TEST_IS_REGULAR))
			return path;
		g_free(path);
	}
	return g_strdup("hintbox-focused-pids");
}

static bool query_focus(struct focused_window *f)
{
	g_autofree gchar *helper = focused_helper_path();
	g_autofree gchar *result = NULL;
	gchar *argv[3] = { helper, NULL, NULL };
	if (g_path_is_absolute(helper)) {
		argv[0] = "python3";
		argv[1] = helper;
	}
	gint status = 0;
	int pid;
	if (!g_spawn_sync(NULL, argv, NULL, G_SPAWN_SEARCH_PATH |
			  G_SPAWN_STDERR_TO_DEV_NULL, NULL, NULL, &result,
			  NULL, &status, NULL) ||
	    !g_spawn_check_wait_status(status, NULL))
		return false;
	if (sscanf(result, "%d\t%127[^\t]\t%d\t%d\t%d\t%d\t%47[^\n]",
		   &pid, f->name, &f->x, &f->y, &f->w, &f->h, f->address) != 7 ||
	    pid <= 0 || f->w <= 0 || f->h <= 0 || !f->address[0])
		return false;
	f->pid = pid;
	return true;
}

static void remember_focus(const struct focused_window *f)
{
	focus_pid = f->pid;
	snprintf(focus_class, sizeof focus_class, "%s", f->name);
	snprintf(focus_address, sizeof focus_address, "%s", f->address);
	win_x = f->x; win_y = f->y;
	win_w = f->w; win_h = f->h;
}

/* case-insensitive substring match: "brave-browser" matches "Brave" */
static int name_matches(const char *app_name)
{
	if (!focus_class[0] || !app_name || !app_name[0])
		return 0;
	char a[128], b[128];
	snprintf(a, sizeof a, "%s", focus_class);
	snprintf(b, sizeof b, "%s", app_name);
	for (char *s = a; *s; s++) *s = (char)tolower((unsigned char)*s);
	for (char *s = b; *s; s++) *s = (char)tolower((unsigned char)*s);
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
	return r->width >= 8 && r->height >= 8;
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
					    ey + eh > wy0 + win_h ||
					    ex + ew / 2 < 0 || ex + ew / 2 >= scr_w ||
					    ey + eh / 2 < 0 || ey + eh / 2 >= scr_h) {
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
		if (child)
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
static bool modifiers_released(int fd)
{
	static const unsigned modifiers[] = {
		KEY_LEFTCTRL, KEY_RIGHTCTRL, KEY_LEFTALT, KEY_RIGHTALT,
		KEY_LEFTMETA, KEY_RIGHTMETA, KEY_LEFTSHIFT, KEY_RIGHTSHIFT,
	};
	const uint64_t end = monotonic_ms() + 700;
	while (running && !stop_requested && monotonic_ms() < end) {
		unsigned char held[(KEY_CNT + 7) / 8] = {0};
		bool clear = true;
		if (ioctl(fd, EVIOCGKEY(sizeof held), held) < 0)
			return false;
		for (size_t i = 0; i < sizeof modifiers / sizeof modifiers[0]; i++) {
			unsigned key = modifiers[i];
			clear &= !(held[key / 8] & (1u << (key % 8)));
		}
		if (clear)
			return true;
		usleep(10000);
	}
	return false;
}

static int find_keyboard(void)
{
	glob_t devices = {0};
	int grabbed = -1;
	if (glob("/dev/input/event*", 0, NULL, &devices) != 0) {
		globfree(&devices);
		return -1;
	}
	/* Prefer the active keyd remap device, then try ordinary keyboards.
	 * No root, udev edits, permission grants, or persistent daemon. */
	for (int pass = 0; pass < 2 && grabbed < 0; pass++) {
		for (size_t i = 0; i < devices.gl_pathc; i++) {
			int fd = open(devices.gl_pathv[i], O_RDWR | O_NONBLOCK | O_CLOEXEC);
			if (fd < 0)
				continue;
			unsigned char bits[(KEY_CNT + 7) / 8] = {0};
			char name[128] = {0};
			ioctl(fd, EVIOCGNAME(sizeof name - 1), name);
			bool keyd = strstr(name, "keyd virtual keyboard") != NULL;
			if ((pass == 0) == keyd &&
			    ioctl(fd, EVIOCGBIT(EV_KEY, sizeof bits), bits) > 0 &&
			    (bits[KEY_A / 8] & (1u << (KEY_A % 8))) &&
			    (bits[KEY_Z / 8] & (1u << (KEY_Z % 8))) &&
			    (bits[KEY_ESC / 8] & (1u << (KEY_ESC % 8))) &&
			    modifiers_released(fd) &&
			    ioctl(fd, EVIOCGRAB, 1) == 0) {
				grabbed = fd;
				break;
			}
			close(fd);
		}
	}
	globfree(&devices);
	return grabbed;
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

static void send_motion(void *data, double dx, double dy)
{
	(void)data;
	zwlr_virtual_pointer_v1_motion(vptr, (uint32_t)monotonic_ms(),
				      wl_fixed_from_double(dx), wl_fixed_from_double(dy));
	zwlr_virtual_pointer_v1_frame(vptr);
}

static void send_button(void *data, unsigned button, bool pressed)
{
	(void)data;
	zwlr_virtual_pointer_v1_button(vptr, (uint32_t)monotonic_ms(), button,
				       pressed ? WL_POINTER_BUTTON_STATE_PRESSED :
						  WL_POINTER_BUTTON_STATE_RELEASED);
	zwlr_virtual_pointer_v1_frame(vptr);
}

static void send_scroll_step(void *data, int steps)
{
	(void)data;
	zwlr_virtual_pointer_v1_axis_discrete(vptr, (uint32_t)monotonic_ms(),
					     WL_POINTER_AXIS_VERTICAL_SCROLL,
					     wl_fixed_from_int(15 * steps), steps);
	zwlr_virtual_pointer_v1_axis_source(vptr, WL_POINTER_AXIS_SOURCE_WHEEL);
	zwlr_virtual_pointer_v1_frame(vptr);
}

static void send_scroll_delta(void *data, double dy)
{
	(void)data;
	zwlr_virtual_pointer_v1_axis(vptr, (uint32_t)monotonic_ms(),
				    WL_POINTER_AXIS_VERTICAL_SCROLL, wl_fixed_from_double(dy));
	/* Hyprland initializes the event in axis(); set the source after it. */
	zwlr_virtual_pointer_v1_axis_source(vptr, WL_POINTER_AXIS_SOURCE_CONTINUOUS);
	zwlr_virtual_pointer_v1_frame(vptr);
}

static void send_scroll_stop(void *data)
{
	(void)data;
	zwlr_virtual_pointer_v1_axis_stop(vptr, (uint32_t)monotonic_ms(),
					 WL_POINTER_AXIS_VERTICAL_SCROLL);
	zwlr_virtual_pointer_v1_axis_source(vptr, WL_POINTER_AXIS_SOURCE_CONTINUOUS);
	zwlr_virtual_pointer_v1_frame(vptr);
}

static void start_pointer_mode(void)
{
	mode = POINTER;
	pointer_begin(&pointer, (struct pointer_sink){
		.motion = send_motion, .button = send_button,
		.scroll_step = send_scroll_step, .scroll_delta = send_scroll_delta,
		.scroll_stop = send_scroll_stop
	});
}

static bool warp_to_hint(const struct hint *hint)
{
	/* Manager v2 binds the original hint pointer to the overlay's output.
	 * v1 cannot identify an output, so never guess on a multi-output layout.
	 * Absolute arguments are unsigned coordinates, NOT Wayland fixed-point. */
	if ((zwlr_virtual_pointer_manager_v1_get_version(vptr_mgr) < 2 &&
	     output_count != 1) || scr_w <= 1 || scr_h <= 1 ||
	    hint->target_x < 0 || hint->target_x >= scr_w ||
	    hint->target_y < 0 || hint->target_y >= scr_h)
		return false;
	zwlr_virtual_pointer_v1_motion_absolute(vptr, (uint32_t)monotonic_ms(),
						(uint32_t)hint->target_x,
						(uint32_t)hint->target_y,
						(uint32_t)scr_w, (uint32_t)scr_h);
	zwlr_virtual_pointer_v1_frame(vptr);
	/* Synchronize the warp so the following click is not sent to the old target. */
	return wl_display_roundtrip(dpy) >= 0;
}

static void activate_hint(const struct hint *hint)
{
	struct focused_window current = {0};
	if (!query_focus(&current) || strcmp(current.address, focus_address) ||
	    current.x != win_x || current.y != win_y ||
	    current.w != win_w || current.h != win_h) {
		fprintf(stderr, "hintbox: focus changed; reopen the hints\n");
		exit_code = 1;
		running = 0;
		return;
	}
	if (stop_requested) {
		running = 0;
		return;
	}

	if (mode == HINT_CLICK && hint->acc) {
		g_autoptr(GError) err = NULL;
		AtspiAction *action = atspi_accessible_get_action_iface(hint->acc);
		bool acted = action && atspi_action_get_n_actions(action, &err) > 0 &&
			     !err && atspi_action_do_action(action, 0, &err) && !err;
		g_clear_object(&action);
		if (acted) {
			running = 0;
			return;
		}
	}
	if (!warp_to_hint(hint) || !running || stop_requested) {
		fprintf(stderr, "hintbox: could not safely move to that hint\n");
		exit_code = 1;
		running = 0;
		return;
	}

	if (mode == HINT_MOVE) {
		zwlr_layer_surface_v1_destroy(hint_layer);
		hint_layer = NULL;
		wl_surface_destroy(hint_surface);
		hint_surface = NULL;
		/* Leave any monitor-specific binding behind for free cursor movement. */
		zwlr_virtual_pointer_v1_destroy(vptr);
		vptr = zwlr_virtual_pointer_manager_v1_create_virtual_pointer(vptr_mgr, seat);
		start_pointer_mode();
		return;
	}
	send_button(NULL, BTN_LEFT, true);
	if (wl_display_flush(dpy) >= 0)
		usleep(30000);
	send_button(NULL, BTN_LEFT, false);
	running = 0;
}

static bool lookup_hint(const char *prefix, size_t len, size_t *found, void *data)
{
	(void)data;
	for (size_t i = 0; i < nr_hints; i++)
		if (hint_matches(hints[i].visible, hints[i].label, prefix, len)) {
			*found = i;
			return true;
		}
	return false;
}

static void handle_hint_key(const struct input_event *ev)
{
	if (ev->value != 1)
		return;
	if (ev->code == KEY_ESC) {
		running = 0;
		return;
	}
	if (ev->code == KEY_BACKSPACE) {
		if (type_len) {
			type_buf[--type_len] = 0;
			redraw_hints();
		}
		return;
	}
	char letter = evdev_to_char(ev->code);
	if (!letter)
		return;
	size_t found = SIZE_MAX;
	if (hint_type(type_buf, &type_len, letter, &found, lookup_hint, NULL) == HINT_PICK && found < nr_hints)
		activate_hint(&hints[found]);
	else
		redraw_hints();
}

/* ---------------- teardown ---------------- */

static void cleanup(void)
{
	/* End simulated drags and scrolling before dropping the pointer or keyboard. */
	if (mode == POINTER && pointer.out.button)
		pointer_release(&pointer);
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
	if (lock_notification)
		hyprland_lock_notification_v1_destroy(lock_notification);
	if (lock_notifier)
		hyprland_lock_notifier_v1_destroy(lock_notifier);
	wl_display_flush(dpy);
	wl_display_disconnect(dpy);
	if (a11y_loop) {
		g_main_loop_unref(a11y_loop);
		atspi_exit();
	}
	if (lock_fd >= 0)
		close(lock_fd);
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

static void usage(FILE *stream)
{
	fputs("Usage: hintbox [--pointer | --hint-move | --help]\n"
	      "  default      Select a two-letter hint to activate a control.\n"
	      "  --hint-move  Select a hint to move there (no click), then steer.\n"
	      "  --pointer    Steer the pointer without hints.\n"
	      "  Arrows/HJKL move, Shift fine, Space/Enter left-click,\n"
	      "  comma middle-click, period right-click, PgUp/PgDn or Y/E: tap to\n"
	      "  scroll one notch, hold for smooth scrolling, release to stop.\n"
	      "  V toggles drag, Esc exits; idle timeout 60 seconds.\n", stream);
}

static bool prepare_hints(void)
{
	if (!compositor || !shm || !layer_shell || !xdg_output_mgr || !wl_output)
		die("missing Wayland globals for hints: compositor, shm, layer-shell or xdg-output");
	xdg_output = zxdg_output_manager_v1_get_xdg_output(xdg_output_mgr, wl_output);
	zxdg_output_v1_add_listener(xdg_output, &xdg_output_listener, NULL);
	dispatch_roundtrip();
	if (!got_geometry || scr_w <= 0 || scr_h <= 0)
		die("did not receive valid output geometry");

	atspi_init();
	enable_a11y();
	a11y_loop = g_main_loop_new(NULL, FALSE);

	struct focused_window window = {0};
	if (!query_focus(&window))
		die("could not identify the focused window; no hints were shown");
	AtspiAccessible *desktop = atspi_get_desktop(0);
	if (!desktop)
		die("cannot reach AT-SPI desktop (is the accessibility bus running?)");
	/* Accessibility trees can populate shortly after opening an app. */
	for (int tries = 0; tries < 16 && !stop_requested && running; tries++) {
		remember_focus(&window);
		walk(desktop, 0);
		if (nr_hints || tries == 15)
			break;
		usleep(100 * 1000);
		if (!query_focus(&window))
			break;
	}
	g_object_unref(desktop);
	if (!running || stop_requested)
		return false;
	assign_labels();
	place_hints();
	if (!nr_hints)
		die("no clickable elements found; try hintbox --pointer");
	draw_hints(hints, nr_hints);
	return running && !stop_requested;
}

static void run_keys(void)
{
	kbd_fd = find_keyboard();
	if (kbd_fd < 0)
		die("cannot grab the session keyboard; release shortcut modifiers and check input access");
	/* Lock events have priority over input. Recheck after the grab and before
	 * reading a single key. On exit cleanup immediately drops the grab. */
	if (wl_display_roundtrip(dpy) < 0) {
		exit_code = 1;
		return;
	}
	struct pollfd pfds[] = {
		{ .fd = wl_display_get_fd(dpy), .events = POLLIN },
		{ .fd = kbd_fd, .events = POLLIN },
	};
	uint64_t last_input = monotonic_ms();
	bool flush_blocked = false;
	while (running && !stop_requested) {
		uint64_t now = monotonic_ms();
		if (now - last_input >= 60000)
			break;
		/* Don't queue timer frames behind a stalled Wayland socket. */
		if (mode == POINTER && !flush_blocked)
			pointer_tick(&pointer, now);
		pfds[0].events = POLLIN;
		flush_blocked = wl_display_flush(dpy) < 0;
		if (flush_blocked) {
			if (errno != EAGAIN) {
				exit_code = 1;
				break;
			}
			pfds[0].events |= POLLOUT;
		}
		const int timeout = mode == POINTER && pointer_needs_tick(&pointer) ? 16 : 200;
		if (poll(pfds, 2, timeout) < 0) {
			if (errno == EINTR)
				continue;
			exit_code = 1;
			break;
		}
		if ((pfds[0].revents | pfds[1].revents) & (POLLERR | POLLHUP | POLLNVAL)) {
			exit_code = 1;
			break;
		}
		if ((pfds[0].revents & POLLIN) && wl_display_dispatch(dpy) < 0) {
			exit_code = 1;
			break;
		}
		if (!(pfds[1].revents & POLLIN))
			continue;
		for (unsigned i = 0; i < 64 && running && !stop_requested; i++) {
			struct input_event ev;
			ssize_t n = read(kbd_fd, &ev, sizeof ev);
			if (n < 0 && errno == EINTR)
				continue;
			if (n < 0 && errno == EAGAIN)
				break;
			if (n != sizeof ev || (ev.type == EV_SYN && ev.code == SYN_DROPPED)) {
				/* Do not leave a simulated button held when input is lost. */
				exit_code = 1;
				running = 0;
				break;
			}
			if (ev.type != EV_KEY)
				continue;
			if (ev.value == 1)
				last_input = monotonic_ms();
			if (mode == POINTER) {
				pointer_key(&pointer, ev.code, ev.value, monotonic_ms());
				if (pointer.cancelled)
					running = 0;
			} else {
				handle_hint_key(&ev);
			}
		}
	}
}

int main(int argc, char **argv)
{
	if (argc == 2 && !strcmp(argv[1], "--help")) {
		usage(stdout);
		return 0;
	}
	if (argc == 2 && !strcmp(argv[1], "--pointer"))
		mode = POINTER;
	else if (argc == 2 && !strcmp(argv[1], "--hint-move"))
		mode = HINT_MOVE;
	else if (argc != 1) {
		usage(stderr);
		return 2;
	}

	setup_modal_session();
	dpy = wl_display_connect(NULL);
	if (!dpy)
		die("cannot connect to Wayland display");
	registry = wl_display_get_registry(dpy);
	wl_registry_add_listener(registry, &registry_listener, NULL);
	dispatch_roundtrip();

	if (!seat || !vptr_mgr)
		die("missing compositor virtual-pointer protocol or Wayland seat");
	if (mode != HINT_CLICK && !lock_notifier)
		die("pointer modes require Hyprland's lock-notification protocol");
	if (lock_notifier) {
		lock_notification = hyprland_lock_notifier_v1_get_lock_notification(lock_notifier);
		hyprland_lock_notification_v1_add_listener(lock_notification, &lock_listener, NULL);
		dispatch_roundtrip();
		if (!running || stop_requested) {
			cleanup();
			return exit_code;
		}
	}
	if (mode != POINTER && wl_output &&
	    zwlr_virtual_pointer_manager_v1_get_version(vptr_mgr) >= 2)
		vptr = zwlr_virtual_pointer_manager_v1_create_virtual_pointer_with_output(
			vptr_mgr, seat, wl_output);
	else
		vptr = zwlr_virtual_pointer_manager_v1_create_virtual_pointer(vptr_mgr, seat);
	if (mode == POINTER)
		start_pointer_mode();
	else if (!prepare_hints()) {
		cleanup();
		return exit_code;
	}
	run_keys();
	cleanup();
	return exit_code;
}
