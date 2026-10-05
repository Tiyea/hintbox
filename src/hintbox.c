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
#include <poll.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>

#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>
#include <cairo/cairo.h>

#include "layer-shell.h"
#include "virtual-pointer.h"
#include "xdg-output.h"

#define MAX_HINTS 64
#define HINT_SIZE 44
#define FONT "sans-serif"
#define BG "#1a1c24"
#define FG "#fafafa"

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
static struct wl_keyboard *kbd;

static int32_t scr_w = 0, scr_h = 0;         /* logical size */
static int32_t out_x = 0, out_y = 0;         /* logical position */
static int got_geometry = 0;
static int registry_roundtrip_done = 0;

static struct wl_surface *hint_surface;
static struct zwlr_layer_surface_v1 *hint_layer;
static struct wl_buffer *hint_buffer;
static int hint_configured = 0;

static struct wl_surface *grab_surface;
static struct zwlr_layer_surface_v1 *grab_layer;

static struct xkb_context *xkb_ctx;
static struct xkb_keymap *xkb_map;
static struct xkb_state *xkb_state;

static int running = 1;
static int exit_code = 0;

/* ---------------- helpers ---------------- */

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
					       &zwlr_layer_shell_v1_interface, 2);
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

/* ---------------- layer surface configure ---------------- */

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

/* ack-only variant for the grab surface (it never gets a buffer) */
static void grab_configure(void *data, struct zwlr_layer_surface_v1 *ls,
			   uint32_t serial, uint32_t w, uint32_t h)
{
	(void)data; (void)w; (void)h;
	zwlr_layer_surface_v1_ack_configure(ls, serial);
}

static const struct zwlr_layer_surface_v1_listener grab_surface_listener = {
	.configure = grab_configure,
	.closed = layer_closed,
};

/* ---------------- hints ---------------- */

struct hint {
	int x, y;
	char label[3];
};

static void draw_hints(struct hint *hints, size_t n)
{
	cairo_surface_t *csfc;
	shm_pool_buffer(scr_w, scr_h, &csfc, &hint_buffer);
	cairo_t *cr = cairo_create(csfc);

	/* fully transparent background */
	cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
	cairo_set_source_rgba(cr, 0, 0, 0, 0);
	cairo_paint(cr);

	double br, bg, bb, fr, fg, fb;
	hex_to_rgb(BG, &br, &bg, &bb);
	hex_to_rgb(FG, &fr, &fg, &fb);

	cairo_select_font_face(cr, FONT, CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
	cairo_set_font_size(cr, HINT_SIZE * 0.45);

	for (size_t i = 0; i < n; i++) {
		/* label badge */
		cairo_set_source_rgba(cr, br, bg, bb, 0.95);
		cairo_rectangle(cr, hints[i].x, hints[i].y, HINT_SIZE, HINT_SIZE);
		cairo_fill(cr);

		/* letter, centered in the badge */
		cairo_text_extents_t ext;
		cairo_text_extents(cr, hints[i].label, &ext);
		cairo_set_source_rgba(cr, fr, fg, fb, 1.0);
		cairo_move_to(cr,
			      hints[i].x + (HINT_SIZE - ext.width) / 2 - ext.x_bearing,
			      hints[i].y + (HINT_SIZE - ext.height) / 2 - ext.y_bearing);
		cairo_show_text(cr, hints[i].label);
	}
	cairo_destroy(cr);

	/* layer surface: full screen overlay */
	hint_surface = wl_compositor_create_surface(compositor);
	hint_layer = zwlr_layer_shell_v1_get_layer_surface(layer_shell, hint_surface,
							   wl_output,
							   ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY,
							   "hintbox");
	zwlr_layer_surface_v1_set_size(hint_layer, 0, 0); /* 0,0 = full output */
	zwlr_layer_surface_v1_set_anchor(hint_layer,
					 ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
					 ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
					 ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
					 ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
	zwlr_layer_surface_v1_set_exclusive_zone(hint_layer, -1);
	zwlr_layer_surface_v1_add_listener(hint_layer, &layer_surface_listener, NULL);
	wl_surface_commit(hint_surface); /* empty commit: triggers the configure */

	/*
	 * Block until the compositor configures the surface, then ack (done in
	 * the listener) and attach the buffer. Attaching before configure is a
	 * protocol error ("layerSurface was not configured, but a buffer was
	 * attached").
	 */
	hint_configured = 0;
	while (!hint_configured) {
		wl_display_flush(dpy);
		if (wl_display_dispatch(dpy) < 0)
			die("dispatch failed waiting for configure");
		check_display();
	}
	wl_surface_attach(hint_surface, hint_buffer, 0, 0);
	wl_surface_commit(hint_surface);
}

/* Generate a two-letter grid of hints across the screen. */
static size_t make_hints(struct hint *hints)
{
	const char *chars = "sadfjklewcmpgh";
	const int nc = 9;                       /* columns */
	const int nr = 3;                       /* rows -> 27 hints */
	size_t n = 0;

	const int step_x = scr_w / nc;
	const int step_y = scr_h / nr;

	for (int row = 0; row < nr; row++) {
		for (int col = 0; col < nc; col++) {
			struct hint *h = &hints[n++];
			h->x = col * step_x + (step_x - HINT_SIZE) / 2;
			h->y = row * step_y + (step_y - HINT_SIZE) / 2;
			/* two letters: row-major over the char set */
			h->label[0] = chars[col % strlen(chars)];
			h->label[1] = chars[row + 3]; /* offset for variety */
			h->label[2] = 0;
		}
	}
	return n;
}

/* ---------------- keyboard grab + input ---------------- */

static char type_buf[4];                     /* accumulated hint keys */
static size_t type_len = 0;
static struct hint hints[MAX_HINTS];
static size_t nr_hints;
static int got_keyboard_grab = 0;

static void kbd_keymap(void *data, struct wl_keyboard *k, uint32_t format, int32_t fd, uint32_t size)
{
	(void)data; (void)k; (void)format;
	char *map_str = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
	if (map_str == MAP_FAILED)
		die("keymap mmap failed");

	xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	xkb_map = xkb_keymap_new_from_string(xkb_ctx, map_str,
					     XKB_KEYMAP_FORMAT_TEXT_V1,
					     XKB_KEYMAP_COMPILE_NO_FLAGS);
	xkb_state = xkb_state_new(xkb_map);
	munmap(map_str, size);
	close(fd);
}

static void kbd_enter(void *data, struct wl_keyboard *k, uint32_t serial,
		      struct wl_surface *s, struct wl_array *keys)
{
	(void)data; (void)k; (void)serial; (void)s; (void)keys;
	got_keyboard_grab = 1;
}

static void kbd_leave(void *data, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s)
{
	(void)data; (void)k; (void)serial; (void)s;
	got_keyboard_grab = 0;
}

static void kbd_key(void *data, struct wl_keyboard *k, uint32_t serial, uint32_t time,
		    uint32_t scancode, uint32_t state)
{
	(void)data; (void)k; (void)serial; (void)time;
	if (state != WL_KEYBOARD_KEY_STATE_PRESSED || !xkb_state)
		return;

	xkb_keysym_t sym = xkb_state_key_get_one_sym(xkb_state, scancode + 8);
	if (sym == XKB_KEY_Escape) {
		running = 0;
		return;
	}

	char key[8];
	if (xkb_keysym_to_utf8(sym, key, sizeof key) <= 0)
		return;
	if (key[0] < 'a' || key[0] > 'z')
		return;

	if (type_len < sizeof type_buf - 1)
		type_buf[type_len++] = key[0];
	type_buf[type_len] = 0;
}

static void kbd_modifiers(void *data, struct wl_keyboard *k, uint32_t serial,
			  uint32_t dep, uint32_t lat, uint32_t lck, uint32_t grp)
{
	(void)data; (void)k; (void)serial; (void)dep; (void)lat; (void)lck;
	if (xkb_state)
		xkb_state_update_mask(xkb_state, dep, lat, lck, 0, 0, grp);
}

static void kbd_repeat(void *data, struct wl_keyboard *k, int32_t rate, int32_t delay)
{
	(void)data; (void)k; (void)rate; (void)delay;
}

static const struct wl_keyboard_listener kbd_listener = {
	.keymap = kbd_keymap,
	.enter = kbd_enter,
	.leave = kbd_leave,
	.key = kbd_key,
	.modifiers = kbd_modifiers,
	.repeat_info = kbd_repeat,
};

/* Invisible 1x1 surface with exclusive keyboard interactivity = the grab. */
static void make_grab_surface(void)
{
	grab_surface = wl_compositor_create_surface(compositor);
	grab_layer = zwlr_layer_shell_v1_get_layer_surface(layer_shell, grab_surface,
							   wl_output,
							   ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY,
							   "hintbox");
	zwlr_layer_surface_v1_set_size(grab_layer, 1, 1);
	zwlr_layer_surface_v1_set_anchor(grab_layer, 0);
	zwlr_layer_surface_v1_set_margin(grab_layer, 0, 0, 0, 0);
	zwlr_layer_surface_v1_set_exclusive_zone(grab_layer, -1);
	zwlr_layer_surface_v1_set_keyboard_interactivity(
		grab_layer, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
	zwlr_layer_surface_v1_add_listener(grab_layer, &grab_surface_listener, NULL);
	wl_surface_commit(grab_surface);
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
		if (strcmp(hints[i].label, type_buf) == 0) {
			warp_and_click(hints[i].x + HINT_SIZE / 2,
				       hints[i].y + HINT_SIZE / 2);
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
	if (hint_layer)
		zwlr_layer_surface_v1_destroy(hint_layer);
	if (hint_surface)
		wl_surface_destroy(hint_surface);
	if (grab_layer)
		zwlr_layer_surface_v1_destroy(grab_layer);
	if (grab_surface)
		wl_surface_destroy(grab_surface);
	if (vptr)
		zwlr_virtual_pointer_v1_destroy(vptr);
	wl_display_flush(dpy);
	wl_display_disconnect(dpy);
}

/* ---------------- main ---------------- */

int main(void)
{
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

	/* keyboard events */
	kbd = wl_seat_get_keyboard(seat);
	if (kbd)
		wl_keyboard_add_listener(kbd, &kbd_listener, NULL);

	/* output geometry */
	if (wl_output) {
		xdg_output = zxdg_output_manager_v1_get_xdg_output(xdg_output_mgr, wl_output);
		zxdg_output_v1_add_listener(xdg_output, &xdg_output_listener, NULL);
	} else {
		die("no output found");
	}

	/* Round 2: receive geometry + keymap */
	dispatch_roundtrip();
	if (!got_geometry)
		die("did not receive output geometry");
	if (!xkb_state)
		die("did not receive keymap");

	nr_hints = make_hints(hints);
	draw_hints(hints, nr_hints);
	make_grab_surface();
	wl_display_flush(dpy);

	/* wait for the keyboard grab, then process keys */
	int grab_tries = 0;
	while (!got_keyboard_grab && grab_tries < 50) {
		wl_display_flush(dpy);
		struct pollfd pfd = { .fd = wl_display_get_fd(dpy), .events = POLLIN };
		if (poll(&pfd, 1, 100) > 0) {
			check_display();
			wl_display_dispatch(dpy);
		}
		grab_tries++;
	}

	/* process events until a hint completes or Esc */
	while (running) {
		check_display();
		if (!running) break;

		if (got_keyboard_grab) {
			match_and_act();
			if (!running) break;
		}

		wl_display_flush(dpy);
		struct pollfd pfd = { .fd = wl_display_get_fd(dpy), .events = POLLIN };
		int r = poll(&pfd, 1, 200);
		if (r < 0) {
			if (errno == EINTR) continue;
			die("poll failed");
		}
		if (r > 0) {
			check_display();
			wl_display_dispatch(dpy);
		}
	}

	cleanup();
	return exit_code;
}
