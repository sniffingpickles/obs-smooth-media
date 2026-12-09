#include "timeline.h"

#include <string.h>

#define BACK_LIMIT_NS   1000000000LL /* raw went backwards by more */
#define AHEAD_LIMIT_NS  2000000000LL /* raw ran ahead of wall time by more */
#define FUTURE_LIMIT_NS 2000000000LL /* unit earlier than the floor by more */
#define JOIN_EARLY_NS   2000000000LL
#define JOIN_LATE_NS    5000000000LL
#define KEEP_EARLY_NS   300000000LL  /* "fits the current epoch" window */
#define KEEP_LATE_NS    JOIN_LATE_NS

const char *timeline_disc_name(enum timeline_disc d)
{
	switch (d) {
	case TIMELINE_DISC_BACK:
		return "jumped back";
	case TIMELINE_DISC_AHEAD:
		return "jumped ahead";
	case TIMELINE_DISC_FUTURE:
		return "points into the future";
	default:
		return "none";
	}
}

void timeline_reset(struct timeline *tl)
{
	memset(tl, 0, sizeof(*tl));
}

void timeline_stream_reset(struct timeline_stream *st)
{
	memset(st, 0, sizeof(*st));
}

static int64_t epoch_offset(const struct timeline *tl, uint32_t id)
{
	return tl->offset[id % TIMELINE_EPOCHS];
}

static bool plausible(int64_t raw, int64_t offset, int64_t arrival,
		      int64_t expected)
{
	int64_t late = (arrival - (raw + offset)) - expected;
	return late >= -JOIN_EARLY_NS && late <= JOIN_LATE_NS;
}

static uint32_t new_epoch(struct timeline *tl, int64_t raw, int64_t arrival,
			  int64_t expected)
{
	uint32_t id = tl->any ? tl->latest + 1 : 0;
	if (tl->any)
		tl->changes++;
	tl->offset[id % TIMELINE_EPOCHS] = arrival - expected - raw;
	tl->latest = id;
	tl->any = true;
	return id;
}

int64_t timeline_offset(struct timeline *tl, struct timeline_stream *st,
			int64_t raw, int64_t arrival, bool floor_valid,
			int64_t floor, bool *new_epoch_out)
{
	if (!tl->any)
		tl->origin = arrival - TIMELINE_START_NS;
	int64_t expected = floor_valid ? floor : tl->origin;
	bool created = false;

	st->disc = TIMELINE_DISC_NONE;
	if (!tl->any) {
		st->epoch = new_epoch(tl, raw, arrival, expected);
		created = true;
	} else if (!st->init) {
		if (plausible(raw, epoch_offset(tl, tl->latest), arrival,
			      expected)) {
			st->epoch = tl->latest;
		} else {
			st->epoch = new_epoch(tl, raw, arrival, expected);
			created = true;
		}
	} else {
		int64_t off = epoch_offset(tl, st->epoch);
		int64_t draw = raw - st->last_raw;
		int64_t darr = arrival - st->last_arrival;
		int64_t late = (arrival - (raw + off)) - expected;
		enum timeline_disc d = TIMELINE_DISC_NONE;
		if (draw < -BACK_LIMIT_NS)
			d = TIMELINE_DISC_BACK;
		else if (draw - darr > AHEAD_LIMIT_NS)
			d = TIMELINE_DISC_AHEAD;
		else if (floor_valid && late < -FUTURE_LIMIT_NS)
			d = TIMELINE_DISC_FUTURE;
		if (d != TIMELINE_DISC_NONE) {
			st->disc = d;
			st->disc_draw = draw;
			st->disc_darr = darr;
			st->disc_late = late;
			if (floor_valid && late >= -KEEP_EARLY_NS &&
			    late <= KEEP_LATE_NS) {
				/* the step was measured from a bad unit */
				st->action = TIMELINE_KEPT;
				st->glitches++;
			} else if (st->epoch != tl->latest &&
				   plausible(raw, epoch_offset(tl, tl->latest),
					     arrival, expected)) {
				st->epoch = tl->latest;
				st->action = TIMELINE_JOINED;
			} else {
				st->epoch = new_epoch(tl, raw, arrival,
						      expected);
				st->action = TIMELINE_NEW;
				created = true;
			}
		}
	}

	st->init = true;
	st->last_raw = raw;
	st->last_arrival = arrival;
	if (new_epoch_out)
		*new_epoch_out = created;
	return epoch_offset(tl, st->epoch);
}
