/* MIT; see LICENSE. Shared by the runtime and tests. */
#ifndef HINTBOX_HINT_SELECTION_H
#define HINTBOX_HINT_SELECTION_H
#include <stdbool.h>
#include <stddef.h>

enum hint_input_result { HINT_REDRAW, HINT_PICK };

static inline bool hint_matches(bool visible, const char *label,
				const char *prefix, size_t length)
{
	return visible && (length < 1 || label[0] == prefix[0]) &&
		(length < 2 || label[1] == prefix[1]);
}

typedef bool (*hint_lookup)(const char *prefix, size_t len, size_t *found, void *data);

static inline enum hint_input_result hint_type(char *prefix, size_t *len,
						char key, size_t *found,
						hint_lookup lookup, void *data)
{
	prefix[(*len)++] = key;
	prefix[*len] = '\0';
	const bool match = lookup(prefix, *len, found, data);
	if (match && *len == 1)
		return HINT_REDRAW;
	/* On match or typo restore the initial state, never leave blank hints. */
	*len = 0;
	prefix[0] = '\0';
	return match ? HINT_PICK : HINT_REDRAW;
}
#endif
