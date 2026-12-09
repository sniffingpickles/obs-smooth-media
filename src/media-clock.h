#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Playout clock: maps OBS system time (ns) to stream media time (ns).
 *
 * The audio output thread appends one linear segment per block it emits
 * (media advances `rate` ns per system ns; rate 0 while stalled). Video asks
 * for the media time at its display instant, which lies inside or just past
 * the emitted segments, so every picture matches the audio heard at the same
 * moment through speed changes, stalls and jumps.
 *
 * Not thread-safe on its own; the owner serializes access.
 */
#define MEDIA_CLOCK_SEGMENTS 256

struct media_clock_seg {
	int64_t t0;  /* system time of segment start */
	int64_t t1;  /* system time of segment end */
	int64_t m0;  /* media time at t0 */
	double rate; /* media ns per system ns; 0 while stalled */
};

struct media_clock {
	struct media_clock_seg segs[MEDIA_CLOCK_SEGMENTS];
	size_t head;  /* index of the oldest segment */
	size_t count; /* number of valid segments */
};

void media_clock_reset(struct media_clock *c);
void media_clock_append(struct media_clock *c, int64_t t0, int64_t t1,
			int64_t m0, double rate);
bool media_clock_started(const struct media_clock *c);

/* Media time at system time t. Inside the emitted range this is exact; past
 * the newest segment it extrapolates at that segment's rate. Returns 0 when
 * the clock has not started. */
int64_t media_clock_at(const struct media_clock *c, int64_t t);

/* Rate of the segment that covers t (0 when stalled or not started). */
double media_clock_rate_at(const struct media_clock *c, int64_t t);
