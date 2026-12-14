#include "pointer_mode.h"
#include "hint_selection.h"

#include <assert.h>
#include <stdio.h>

struct record {
	unsigned moves, buttons, scrolls, button;
	bool state;
	int steps;
	double x, y;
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
	struct pointer_sink sink = { &r, motion, button, scroll };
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
	pointer_key(&m, KEY_E, 1, 14506);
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
	puts("pointer and hint-selection checks passed");
}
