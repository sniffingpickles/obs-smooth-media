#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Arrival-delay statistics for the latency controller.
 *
 * For every received access unit the transit delay d = arrival - due is
 * recorded, where `due` is the unit's media time (minus any extra processing
 * the unit needs before it can be shown, e.g. video decode). The "floor" is
 * the fastest transit seen, with a slow upward leak so it follows a sender
 * clock that runs slow. A unit's lateness is d - floor.
 *
 * Lateness maxima are kept per one-second bucket over the last 20 seconds.
 * The 80th percentile of those maxima is the delay that keeps 80% of seconds
 * free of late units: constant jitter raises it, isolated spikes do not.
 *
 * Spikes (a second far later than that percentile: the link held everything
 * back, then released it in a burst) are remembered for a minute. One spike
 * is an accident; when they repeat, the spike level is the second largest of
 * them, the delay that would have ridden out all but the worst.
 *
 * Not thread-safe on its own; the owner serializes access.
 */
#define JITTER_BUCKETS 20
#define JITTER_SPIKES  8

struct jitter_spike {
	int64_t t;    /* wall time its last second ended */
	int64_t size; /* its largest lateness */
};

struct jitter_stats {
	bool floor_valid;
	int64_t floor;
	int64_t floor_t;
	int64_t leak_per_s; /* ns of upward floor drift allowed per second */

	int64_t bucket_t0;
	int64_t bucket_max;
	int64_t buckets[JITTER_BUCKETS];
	size_t nbuckets;
	size_t bhead;

	int64_t grace_until; /* lateness ignored before this wall time */
	int64_t last_late;   /* lateness of the newest unit */

	struct jitter_spike spikes[JITTER_SPIKES];
	size_t nspikes;
	size_t shead;
	bool spike_open; /* the newest completed second belonged to a spike */
};

void jitter_reset(struct jitter_stats *js);
/* Ignore lateness (not the floor) until wall time t: connect bursts. */
void jitter_grace(struct jitter_stats *js, int64_t until);
int64_t jitter_floor_at(const struct jitter_stats *js, int64_t t);
void jitter_add(struct jitter_stats *js, int64_t arrival, int64_t due);
/* Rotates buckets up to wall time now (call periodically). */
void jitter_tick(struct jitter_stats *js, int64_t now);
/* Quantile (0..1) of per-second lateness maxima; 0 when no history. */
int64_t jitter_quantile(const struct jitter_stats *js, double q);
/* Lateness maximum of the newest completed bucket. */
int64_t jitter_last_bucket(const struct jitter_stats *js);
/* The second largest spike of the last minute (the second in progress
 * included), or 0 with fewer than two. */
int64_t jitter_spike_level(const struct jitter_stats *js, int64_t now);
