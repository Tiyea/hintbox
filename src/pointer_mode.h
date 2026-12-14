/* MIT; see LICENSE. User-driven keyboard pointer, independent of Wayland. */
#ifndef HINTBOX_POINTER_MODE_H
#define HINTBOX_POINTER_MODE_H
#include <stdbool.h>
#include <stdint.h>
#include <linux/input.h>

struct pointer_sink {
	void *data;
	void (*motion)(void *data, double dx, double dy);
	void (*button)(void *data, unsigned button, bool pressed);
	void (*scroll_step)(void *data, int steps);
	void (*scroll_delta)(void *data, double dy);
	void (*scroll_stop)(void *data);
};

struct pointer_mode {
	struct pointer_sink out;
	bool held[KEY_CNT];
	bool dragging, cancelled;
	uint64_t hold_at, last_tick;
	bool scroll_active;
	uint64_t scroll_hold_at, scroll_last_tick;
};

void pointer_begin(struct pointer_mode *mode, struct pointer_sink out);
void pointer_key(struct pointer_mode *mode, unsigned key, int value, uint64_t now);
bool pointer_moving(const struct pointer_mode *mode);
bool pointer_needs_tick(const struct pointer_mode *mode);
void pointer_tick(struct pointer_mode *mode, uint64_t now);
void pointer_release(struct pointer_mode *mode);
#endif
