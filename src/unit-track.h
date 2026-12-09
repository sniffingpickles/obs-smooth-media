#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Remembers which media-time ranges a stream has delivered (one entry per
 * received access unit), independent of what the decoder already consumed.
 * The player uses it to tell "data exhausted" (stall) from "hole in the
 * media" (lost packets or a sender restart) from "data present".
 *
 * Not thread-safe on its own; the owner serializes access.
 */
#define UNIT_TRACK_CAP 2048

struct unit_track {
	int64_t m[UNIT_TRACK_CAP];
	int64_t dur[UNIT_TRACK_CAP];
	size_t head;
	size_t count;
	int64_t frontier; /* max(m + dur) ever added since reset */
	bool any;
};

void unit_track_reset(struct unit_track *t);
void unit_track_add(struct unit_track *t, int64_t m, int64_t dur);
/* Media time one past the newest unit, or INT64_MIN when empty. */
int64_t unit_track_frontier(const struct unit_track *t);
/* True when m lies within a unit, or within `gap_tol` after one (a single
 * lost frame does not make a hole). */
bool unit_track_covers(const struct unit_track *t, int64_t m, int64_t gap_tol);
/* Earliest unit start after m, or INT64_MAX. */
int64_t unit_track_next_after(const struct unit_track *t, int64_t m);
/* Forgets units that ended well before m. */
void unit_track_prune(struct unit_track *t, int64_t m);
