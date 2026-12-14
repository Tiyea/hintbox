/* MIT; see LICENSE. No dependency on an accessibility tree or keyboard layout. */
#include "pointer_mode.h"
#include <string.h>

enum { SCROLL_HOLD_MS = 180, SCROLL_FRAME_MS = 16, SCROLL_MAX_FRAME_MS = 32 };

static void direction(const struct pointer_mode *m, int *x, int *y)
{
	*x = (m->held[KEY_RIGHT] || m->held[KEY_L]) -
	     (m->held[KEY_LEFT] || m->held[KEY_H]);
	*y = (m->held[KEY_DOWN] || m->held[KEY_J]) -
	     (m->held[KEY_UP] || m->held[KEY_K]);
}

static int scroll_direction(const struct pointer_mode *m)
{
	return (m->held[KEY_PAGEDOWN] || m->held[KEY_E]) -
	       (m->held[KEY_PAGEUP] || m->held[KEY_Y]);
}

static void stop_scroll(struct pointer_mode *m)
{
	if (m->scroll_active) {
		m->scroll_active = false;
		m->out.scroll_stop(m->out.data);
	}
}

static bool fine(const struct pointer_mode *m)
{
	return m->held[KEY_LEFTSHIFT] || m->held[KEY_RIGHTSHIFT];
}

static void move(struct pointer_mode *m, int x, int y, double distance)
{
	if (!x && !y)
		return;
	if (x && y)
		distance *= 0.7071067811865476;
	m->out.motion(m->out.data, x * distance, y * distance);
}

void pointer_begin(struct pointer_mode *m, struct pointer_sink out)
{
	*m = (struct pointer_mode){ .out = out };
}

bool pointer_moving(const struct pointer_mode *m)
{
	int x, y;
	direction(m, &x, &y);
	return x || y;
}

bool pointer_needs_tick(const struct pointer_mode *m)
{
	return !m->cancelled && (pointer_moving(m) || scroll_direction(m));
}

void pointer_release(struct pointer_mode *m)
{
	stop_scroll(m);
	if (m->dragging) {
		m->out.button(m->out.data, BTN_LEFT, false);
		m->dragging = false;
	}
	memset(m->held, 0, sizeof m->held);
	m->cancelled = true;
}

static void click(struct pointer_mode *m, unsigned button)
{
	if (m->dragging)
		return; /* V to drop first; never synthesize an extra click during a drag. */
	m->out.button(m->out.data, button, true);
	m->out.button(m->out.data, button, false);
}

void pointer_key(struct pointer_mode *m, unsigned key, int value, uint64_t now)
{
	if (key >= KEY_CNT || m->cancelled || (value != 0 && value != 1) ||
	    m->held[key] == (value == 1))
		return; /* Ignore the OS key-repeat events, including click keys. */

	const int old_scroll = scroll_direction(m);
	int old_x, old_y, x, y;
	direction(m, &old_x, &old_y);
	m->held[key] = value == 1;
	direction(m, &x, &y);
	if (old_x != x || old_y != y) {
		m->hold_at = m->last_tick = now;
		if (value == 1)
			move(m, x, y, fine(m) ? 1 : 8);
	}

	const int scroll = scroll_direction(m);
	if (scroll != old_scroll) {
		stop_scroll(m);
		m->scroll_hold_at = m->scroll_last_tick = now;
		if (scroll && value == 1)
			m->out.scroll_step(m->out.data, scroll);
	}

	if (value == 0)
		return;
	switch (key) {
	case KEY_ESC: pointer_release(m); break;
	case KEY_ENTER:
	case KEY_KPENTER:
	case KEY_SPACE: click(m, BTN_LEFT); break;
	case KEY_COMMA: click(m, BTN_MIDDLE); break;
	case KEY_DOT: click(m, BTN_RIGHT); break;
	case KEY_V:
		m->dragging = !m->dragging;
		m->out.button(m->out.data, BTN_LEFT, m->dragging);
		break;
	}
}

static void tick_scroll(struct pointer_mode *m, uint64_t now)
{
	const int scroll = scroll_direction(m);
	if (!scroll || now < m->scroll_hold_at || now - m->scroll_hold_at < SCROLL_HOLD_MS ||
	    now < m->scroll_last_tick || now - m->scroll_last_tick < SCROLL_FRAME_MS)
		return;

	/* Start with one frame of distance, not the entire initial hold delay.
	 * Cap each frame after a stall; do not replay missed scroll frames. */
	uint64_t elapsed = m->scroll_active ? now - m->scroll_last_tick : SCROLL_FRAME_MS;
	if (elapsed > SCROLL_MAX_FRAME_MS)
		elapsed = SCROLL_MAX_FRAME_MS;
	m->scroll_last_tick = now;
	m->scroll_active = true;
	m->out.scroll_delta(m->out.data, scroll * 360.0 * elapsed / 1000.0);
}

void pointer_tick(struct pointer_mode *m, uint64_t now)
{
	if (m->cancelled)
		return;
	tick_scroll(m, now);
	int x, y;
	direction(m, &x, &y);
	if ((!x && !y) || now < m->hold_at ||
	    now - m->hold_at < 140 || now <= m->last_tick)
		return;
	const uint64_t elapsed = now - m->last_tick;
	m->last_tick = now;
	double speed = 180.0 + (now - m->hold_at - 140) * 0.8;
	if (speed > 1100)
		speed = 1100;
	if (fine(m))
		speed = 52.0;
	/* Never jump across the screen if the compositor or machine stalled. */
	move(m, x, y, speed * (elapsed > 32 ? 32 : elapsed) / 1000.0);
}
