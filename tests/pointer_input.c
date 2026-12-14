#include "pointer_mode.h"
#include "hint_selection.h"

#include <assert.h>
#include <stdio.h>

struct record {
	unsigned moves, buttons, scrolls, scroll_frames, scroll_stops, button;
	bool state;
	int steps;
	double x, y, scroll_dy;
};

static void motion(void *d, double x, double y)
{
	struct record *r = d;
	r->moves++;
	r->x = x;
	r->y = y;
}
static void button(void *d, unsigned button_code, bool down)
{
	struct record *r = d;
	r->buttons++;
	r->button = button_code;
	r->state = down;
}
static void scroll(void *d, int steps)
{
	struct record *r = d;
	r->scrolls++;
	r->steps = steps;
}
static void scroll_delta(void *d, double dy)
{
	struct record *r = d;
	r->scroll_frames++;
	r->scroll_dy = dy;
}
static void scroll_stop(void *d)
{
	struct record *r = d;
	r->scroll_stops++;
}
static struct pointer_sink recording_sink(struct record *r)
{
	return (struct pointer_sink){
		.data = r, .motion = motion, .button = button,
		.scroll_step = scroll, .scroll_delta = scroll_delta, .scroll_stop = scroll_stop,
	};
}

static void test_scroll(void)
{
	const unsigned keys[] = { KEY_PAGEUP, KEY_Y, KEY_PAGEDOWN, KEY_E };
	struct pointer_mode m;
	for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++) {
		struct record r = {0};
		const unsigned key = keys[i];
		const int sign = i < 2 ? -1 : 1;
		pointer_begin(&m, recording_sink(&r));
		assert(!pointer_needs_tick(&m));
		pointer_key(&m, key, 0, 100); /* Ignore an unmatched release. */
		pointer_key(&m, key, 1, 101);
		assert(r.scrolls == 1 && r.steps == sign && pointer_needs_tick(&m));
		pointer_key(&m, key, 0, 130);
		pointer_tick(&m, 500);
		assert(r.scrolls == 1 && r.scroll_frames == 0 && r.scroll_stops == 0);
		assert(!pointer_needs_tick(&m));

		pointer_key(&m, key, 1, 1000);
		pointer_key(&m, key, 1, 1002); /* Duplicate press is not another notch. */
		pointer_key(&m, key, 2, 1100); /* No dependency on OS auto-repeat. */
		pointer_tick(&m, 1179);
		assert(r.scrolls == 2 && r.scroll_frames == 0);
		pointer_tick(&m, 1180);
		assert(r.scroll_frames == 1 && r.scroll_dy * sign > 5 && r.scroll_dy * sign < 6);
		pointer_tick(&m, 1181);
		pointer_tick(&m, 1195);
		assert(r.scroll_frames == 1);
		pointer_tick(&m, 1200);
		assert(r.scroll_frames == 2 && r.scroll_dy * sign > 7 && r.scroll_dy * sign < 8);
		pointer_tick(&m, 9999); /* No huge catch-up jump or frame burst. */
		assert(r.scroll_frames == 3 && r.scroll_dy * sign > 11 && r.scroll_dy * sign < 12);
		pointer_key(&m, key, 0, 10000);
		assert(r.scroll_stops == 1 && !pointer_needs_tick(&m));
		pointer_key(&m, key, 2, 10001);
		pointer_tick(&m, 10500);
		pointer_release(&m);
		assert(r.scrolls == 2 && r.scroll_frames == 3 && r.scroll_stops == 1);
	}

	struct record r = {0};
	const struct pointer_sink sink = recording_sink(&r);
	pointer_begin(&m, sink);
	pointer_key(&m, KEY_PAGEUP, 1, 10);
	pointer_tick(&m, 190);
	pointer_key(&m, KEY_Y, 1, 196);
	pointer_key(&m, KEY_PAGEUP, 0, 200);
	pointer_tick(&m, 208);
	assert(r.scrolls == 1 && r.scroll_frames == 2 && r.scroll_stops == 0);
	pointer_key(&m, KEY_E, 1, 210); /* Opposing directions cancel, immediately. */
	pointer_tick(&m, 490);
	assert(r.scrolls == 1 && r.scroll_frames == 2 && r.scroll_stops == 1);
	assert(!pointer_needs_tick(&m));
	pointer_key(&m, KEY_Y, 0, 500); /* Resume down without a second notch. */
	pointer_key(&m, KEY_RIGHT, 1, 505);
	pointer_tick(&m, 680);
	assert(r.scrolls == 1 && r.scroll_frames == 3 && r.scroll_dy > 0 && r.moves == 2);
	pointer_key(&m, KEY_ESC, 1, 681);
	pointer_tick(&m, 2000);
	assert(r.scroll_stops == 2 && r.scroll_frames == 3 && r.moves == 2 && !pointer_needs_tick(&m));

	pointer_begin(&m, sink);
	pointer_key(&m, KEY_PAGEDOWN, 1, 3000);
	pointer_tick(&m, 3180);
	pointer_release(&m); /* Idle timeout / disconnect / stop / session lock. */
	pointer_tick(&m, 4000);
	assert(r.scroll_stops == 3 && r.scroll_frames == 4 && !pointer_needs_tick(&m));
	pointer_begin(&m, sink);
	pointer_tick(&m, 5000);
	assert(r.scroll_stops == 3 && r.scroll_frames == 4 && !pointer_needs_tick(&m));
}

static bool lookup(const char *prefix, size_t len, size_t *found, void *data)
{
	(void)data;
	const char *labels[] = { "ak", "aj", "as" };
	for (size_t i = 0; i < 3; i++)
		if (hint_matches(i != 1, labels[i], prefix, len)) {
			*found = i;
			return true;
		}
	return false;
}

int main(void)
{
	struct record r = {0};
	struct pointer_mode m;
	struct pointer_sink sink = recording_sink(&r);
	pointer_begin(&m, sink);
	assert(!pointer_moving(&m));

	pointer_key(&m, KEY_L, 1, 100);
	assert(r.moves == 1 && r.x == 8 && r.y == 0 && pointer_moving(&m));
	pointer_key(&m, KEY_L, 2, 101);
	pointer_tick(&m, 239);
	assert(r.moves == 1);
	pointer_tick(&m, 256);
	assert(r.moves == 2 && r.x > 0 && r.x <= 8);
	pointer_tick(&m, 256 + 9999);
	assert(r.moves == 3 && r.x > 30 && r.x <= 36);
	pointer_key(&m, KEY_L, 0, 11000);
	pointer_tick(&m, 11064);
	assert(r.moves == 3 && !pointer_moving(&m));

	pointer_key(&m, KEY_LEFTSHIFT, 1, 12000);
	pointer_key(&m, KEY_UP, 1, 12001);
	assert(r.moves == 4 && r.y == -1);
	pointer_key(&m, KEY_RIGHT, 1, 12002);
	assert(r.moves == 5 && r.x > 0 && r.x < 1 && r.x == -r.y);
	pointer_key(&m, KEY_LEFT, 1, 12003);
	assert(r.moves == 6 && r.x == 0 && r.y == -1);
	pointer_key(&m, KEY_DOWN, 1, 12004);
	pointer_tick(&m, 14500);
	assert(r.moves == 6 && !pointer_moving(&m));

	pointer_key(&m, KEY_SPACE, 1, 14501);
	assert(r.buttons == 2 && r.button == BTN_LEFT && !r.state);
	pointer_key(&m, KEY_SPACE, 2, 14502);
	assert(r.buttons == 2);
	pointer_key(&m, KEY_COMMA, 1, 14503);
	assert(r.buttons == 4 && r.button == BTN_MIDDLE && !r.state);
	pointer_key(&m, KEY_DOT, 1, 14504);
	assert(r.buttons == 6 && r.button == BTN_RIGHT && !r.state);
	pointer_key(&m, KEY_PAGEUP, 1, 14505);
	assert(r.scrolls == 1 && r.steps == -1);
	pointer_key(&m, KEY_PAGEUP, 0, 14506);
	pointer_key(&m, KEY_E, 1, 14507);
	assert(r.scrolls == 2 && r.steps == 1);

	pointer_key(&m, KEY_V, 1, 14510);
	pointer_key(&m, KEY_V, 2, 14511);
	pointer_key(&m, KEY_ENTER, 1, 14512);
	assert(r.buttons == 7 && r.button == BTN_LEFT && r.state && m.dragging);
	pointer_key(&m, KEY_V, 0, 14513);
	pointer_key(&m, KEY_V, 1, 14514);
	assert(r.buttons == 8 && !r.state && !m.dragging);
	pointer_key(&m, KEY_V, 0, 14515);
	pointer_key(&m, KEY_V, 1, 14516);
	pointer_key(&m, KEY_ESC, 1, 14517);
	pointer_release(&m);
	assert(r.buttons == 10 && !r.state && m.cancelled && !pointer_moving(&m));
	pointer_key(&m, KEY_V, 1, 14518);
	assert(r.buttons == 10);

	pointer_begin(&m, sink);
	pointer_key(&m, KEY_V, 1, 14700);
	pointer_release(&m); /* timeout, disconnect or TERM cleanup */
	assert(r.buttons == 12 && !r.state && !m.dragging);
	assert(hint_matches(true, "ak", "", 0));
	assert(hint_matches(true, "ak", "a", 1));
	assert(hint_matches(true, "ak", "ak", 2));
	assert(!hint_matches(false, "ak", "ak", 2));
	assert(!hint_matches(true, "ak", "ai", 2));
	assert(hint_matches(true, "ak", "", 0));
	char prefix[3] = {0};
	size_t len = 0, selected = 99;
	assert(hint_type(prefix, &len, 'a', &selected, lookup, NULL) == HINT_REDRAW && len == 1);
	assert(hint_type(prefix, &len, 'i', &selected, lookup, NULL) == HINT_REDRAW && len == 0);
	assert(prefix[0] == 0);
	assert(hint_type(prefix, &len, 'a', &selected, lookup, NULL) == HINT_REDRAW && len == 1);
	assert(hint_type(prefix, &len, 'j', &selected, lookup, NULL) == HINT_REDRAW && len == 0);
	assert(prefix[0] == 0);
	assert(hint_type(prefix, &len, 'a', &selected, lookup, NULL) == HINT_REDRAW && len == 1);
	assert(hint_type(prefix, &len, 's', &selected, lookup, NULL) == HINT_PICK && selected == 2);
	test_scroll();
	puts("pointer movement, tap/hold scrolling and hint-selection checks passed");
}
