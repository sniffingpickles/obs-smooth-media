#pragma once

#include <stdbool.h>
#include <stdint.h>

/*
 * Maps raw stream timestamps onto one continuous media axis.
 *
 * Media time is kept in the same units as OBS system time (ns): when a
 * timestamp epoch starts, its offset is chosen so the unit looks exactly as
 * late as the fastest transit seen so far. Within an epoch, timestamps pass
 * through untouched (the sender's own A/V relationship is preserved).
 *
 * The axis starts at TIMELINE_START_NS rather than at the system clock: the
 * player does its arithmetic on media time in doubles, which hold whole
 * nanoseconds only up to 2^53 (104 days), and a server's uptime can exceed
 * that. Only differences between media time and arrival time matter.
 *
 * A new epoch starts when a stream's timestamps jump backwards, jump ahead
 * further than wall time elapsed, or point into the future. A sender restart,
 * a reconnect to a new session and new MPEG-TS PIDs therefore all become a
 * gap on the media axis, which the player handles like any other gap. The
 * other stream joins the newest epoch when its timestamps fit it, so audio
 * and video stay aligned across the change.
 *
 * A jump measured against a single bad timestamp (a unit damaged by packet
 * loss) is not a new epoch: when the unit still fits its current epoch
 * closely, the stream stays where it is.
 */
#define TIMELINE_EPOCHS   16
#define TIMELINE_START_NS 1000000000000LL /* media time of the first unit */

enum timeline_disc {
	TIMELINE_DISC_NONE,
	TIMELINE_DISC_BACK,   /* raw went backwards */
	TIMELINE_DISC_AHEAD,  /* raw ran ahead of wall time */
	TIMELINE_DISC_FUTURE, /* unit earlier than the floor allows */
};

enum timeline_action {
	TIMELINE_KEPT,   /* fits the current epoch: a glitch, not a change */
	TIMELINE_JOINED, /* joined the newest epoch (another stream made it) */
	TIMELINE_NEW,    /* started a new epoch */
};

struct timeline_stream {
	bool init;
	uint32_t epoch;
	int64_t last_raw;
	int64_t last_arrival;

	/* Describes the last unit, for logging: disc is NONE unless that unit
	 * tripped a check; the rest is only set when it did. */
	enum timeline_disc disc;
	enum timeline_action action;
	int64_t disc_draw;  /* raw step from the previous unit */
	int64_t disc_darr;  /* arrival step from the previous unit */
	int64_t disc_late;  /* lateness in the epoch it was in */
	uint64_t glitches;  /* discontinuities kept in the current epoch */
};

struct timeline {
	int64_t offset[TIMELINE_EPOCHS];
	uint32_t latest;
	bool any;
	uint64_t changes;
	int64_t origin; /* transit assumed until the floor is known */
};

void timeline_reset(struct timeline *tl);
void timeline_stream_reset(struct timeline_stream *st);

/* Returns the offset to add to this unit's raw timestamps (ns). `raw` must be
 * monotonic in arrival order (DTS for video). `floor` is the current fastest
 * transit (arrival - media), used only when floor_valid. Sets *new_epoch when
 * this unit started an epoch. */
int64_t timeline_offset(struct timeline *tl, struct timeline_stream *st,
			int64_t raw, int64_t arrival, bool floor_valid,
			int64_t floor, bool *new_epoch);

const char *timeline_disc_name(enum timeline_disc d);
