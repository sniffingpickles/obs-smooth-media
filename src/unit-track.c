#include "unit-track.h"

#include <string.h>

void unit_track_reset(struct unit_track *t)
{
	t->head = 0;
	t->count = 0;
	t->frontier = INT64_MIN;
	t->any = false;
}

void unit_track_add(struct unit_track *t, int64_t m, int64_t dur)
{
	if (dur <= 0)
		dur = 1;
	size_t idx;
	if (t->count < UNIT_TRACK_CAP) {
		idx = (t->head + t->count) % UNIT_TRACK_CAP;
		t->count++;
	} else {
		idx = t->head;
		t->head = (t->head + 1) % UNIT_TRACK_CAP;
	}
	t->m[idx] = m;
	t->dur[idx] = dur;
	if (!t->any || m + dur > t->frontier)
		t->frontier = m + dur;
	t->any = true;
}

int64_t unit_track_frontier(const struct unit_track *t)
{
	return t->any ? t->frontier : INT64_MIN;
}

bool unit_track_covers(const struct unit_track *t, int64_t m, int64_t gap_tol)
{
	for (size_t i = 0; i < t->count; i++) {
		size_t idx = (t->head + i) % UNIT_TRACK_CAP;
		if (t->m[idx] <= m && m < t->m[idx] + t->dur[idx] + gap_tol)
			return true;
	}
	return false;
}

int64_t unit_track_next_after(const struct unit_track *t, int64_t m)
{
	int64_t best = INT64_MAX;
	for (size_t i = 0; i < t->count; i++) {
		size_t idx = (t->head + i) % UNIT_TRACK_CAP;
		if (t->m[idx] > m && t->m[idx] < best)
			best = t->m[idx];
	}
	return best;
}

void unit_track_prune(struct unit_track *t, int64_t m)
{
	/* Units are added roughly in order; drop from the oldest while they end
	 * more than 2 s before m. Out-of-order leftovers age out by capacity. */
	while (t->count) {
		size_t idx = t->head;
		if (t->m[idx] + t->dur[idx] >= m - 2000000000LL)
			break;
		t->head = (t->head + 1) % UNIT_TRACK_CAP;
		t->count--;
	}
}
