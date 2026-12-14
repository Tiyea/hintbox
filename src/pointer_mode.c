/* MIT; see LICENSE. No dependency on an accessibility tree or keyboard layout. */
#include "pointer_mode.h"
#include <string.h>

static void direction(const struct pointer_mode *m, int *x, int *y)
{
	*x = (m->held[KEY_RIGHT] || m->held[KEY_L]) -
	     (m->held[KEY_LEFT] || m->held[KEY_H]);
	*y = (m->held[KEY_DOWN] || m->held[KEY_J]) -
	     (m->held[KEY_UP] || m->held[KEY_K]);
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

void pointer_release(struct pointer_mode *m)
{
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

	int old_x, old_y, x, y;
	direction(m, &old_x, &old_y);
	m->held[key] = value == 1;
	direction(m, &x, &y);
	if (old_x != x || old_y != y) {
		m->hold_at = m->last_tick = now;
		if (value == 1)
			move(m, x, y, fine(m) ? 1 : 8);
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
	case KEY_PAGEUP:
	case KEY_Y: m->out.scroll(m->out.data, -1); break;
	case KEY_PAGEDOWN:
	case KEY_E: m->out.scroll(m->out.data, 1); break;
	case KEY_V:
		m->dragging = !m->dragging;
		m->out.button(m->out.data, BTN_LEFT, m->dragging);
		break;
	}
}

void pointer_tick(struct pointer_mode *m, uint64_t now)
{
	int x, y;
	direction(m, &x, &y);
	if (m->cancelled || (!x && !y) || now < m->hold_at ||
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
