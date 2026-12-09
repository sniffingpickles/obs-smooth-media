#include "jitter-stats.h"

#include <stdlib.h>
#include <string.h>

#define BUCKET_NS 1000000000LL
#define SPIKE_MIN_NS    300000000LL   /* smaller lateness is never a spike */
#define SPIKE_WINDOW_NS 60000000000LL /* spikes are remembered this long */

static int64_t quantile(const struct jitter_stats *js, double q,
			bool with_current);

void jitter_reset(struct jitter_stats *js)
{
	memset(js, 0, sizeof(*js));
	js->leak_per_s = 10000000LL; /* 10 ms/s, tracks a sender 1% slow */
}

void jitter_grace(struct jitter_stats *js, int64_t until)
{
	if (until > js->grace_until)
		js->grace_until = until;
}

int64_t jitter_floor_at(const struct jitter_stats *js, int64_t t)
{
	if (!js->floor_valid)
		return 0;
	int64_t dt = t - js->floor_t;
	if (dt <= 0)
		return js->floor;
	return js->floor + (int64_t)((double)dt * (double)js->leak_per_s / 1e9);
}

static void push_bucket(struct jitter_stats *js, int64_t v)
{
	size_t idx = (js->bhead + js->nbuckets) % JITTER_BUCKETS;
	if (js->nbuckets < JITTER_BUCKETS) {
		js->nbuckets++;
	} else {
		idx = js->bhead;
		js->bhead = (js->bhead + 1) % JITTER_BUCKETS;
	}
	js->buckets[idx] = v;
}

/* A second far later than the usual worst: the link held data back. Needs a
 * few seconds of history to know what usual is. */
static bool is_spike(const struct jitter_stats *js, int64_t v)
{
	return js->nbuckets >= 5 && v >= SPIKE_MIN_NS &&
	       v > 2 * quantile(js, 0.8, false);
}

static void note_second(struct jitter_stats *js, int64_t v, int64_t end)
{
	bool spike = is_spike(js, v);
	if (spike && js->spike_open && js->nspikes) {
		/* the burst went on into this second: same spike */
		struct jitter_spike *last =
			&js->spikes[(js->shead + js->nspikes - 1) % JITTER_SPIKES];
		if (v > last->size)
			last->size = v;
		last->t = end;
	} else if (spike) {
		size_t idx = (js->shead + js->nspikes) % JITTER_SPIKES;
		if (js->nspikes < JITTER_SPIKES) {
			js->nspikes++;
		} else {
			idx = js->shead;
			js->shead = (js->shead + 1) % JITTER_SPIKES;
		}
		js->spikes[idx].t = end;
		js->spikes[idx].size = v;
	}
	js->spike_open = spike;
}

void jitter_tick(struct jitter_stats *js, int64_t now)
{
	if (!js->bucket_t0) {
		js->bucket_t0 = now;
		return;
	}
	int rotations = 0;
	while (now - js->bucket_t0 >= BUCKET_NS) {
		note_second(js, js->bucket_max, js->bucket_t0 + BUCKET_NS);
		push_bucket(js, js->bucket_max);
		js->bucket_max = 0;
		js->bucket_t0 += BUCKET_NS;
		if (++rotations > JITTER_BUCKETS) {
			js->bucket_t0 = now;
			break;
		}
	}
}

void jitter_add(struct jitter_stats *js, int64_t arrival, int64_t due)
{
	int64_t d = arrival - due;
	int64_t f = jitter_floor_at(js, arrival);
	if (!js->floor_valid || d < f) {
		js->floor = d;
		js->floor_t = arrival;
		js->floor_valid = true;
		f = d;
	}
	int64_t late = d - f;
	js->last_late = late;
	jitter_tick(js, arrival);
	if (arrival < js->grace_until)
		return;
	if (late > js->bucket_max)
		js->bucket_max = late;
}

static int cmp_i64(const void *a, const void *b)
{
	int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
	return (x > y) - (x < y);
}

int64_t jitter_quantile(const struct jitter_stats *js, double q)
{
	/* the bucket in progress counts too, so a fresh stream adapts fast */
	return quantile(js, q, true);
}

static int64_t quantile(const struct jitter_stats *js, double q,
			bool with_current)
{
	int64_t v[JITTER_BUCKETS + 1];
	size_t n = 0;
	for (size_t i = 0; i < js->nbuckets; i++)
		v[n++] = js->buckets[(js->bhead + i) % JITTER_BUCKETS];
	if (with_current)
		v[n++] = js->bucket_max;
	if (!n)
		return 0;
	if (n < 5) {
		int64_t mx = 0;
		for (size_t i = 0; i < n; i++)
			if (v[i] > mx)
				mx = v[i];
		return mx;
	}
	qsort(v, n, sizeof(v[0]), cmp_i64);
	size_t idx = (size_t)(q * (double)(n - 1) + 0.5);
	if (idx >= n)
		idx = n - 1;
	return v[idx];
}

int64_t jitter_last_bucket(const struct jitter_stats *js)
{
	if (!js->nbuckets)
		return js->bucket_max;
	return js->buckets[(js->bhead + js->nbuckets - 1) % JITTER_BUCKETS];
}

int64_t jitter_spike_level(const struct jitter_stats *js, int64_t now)
{
	int64_t v[JITTER_SPIKES + 1];
	size_t n = 0;
	for (size_t i = 0; i < js->nspikes; i++) {
		const struct jitter_spike *sp =
			&js->spikes[(js->shead + i) % JITTER_SPIKES];
		if (now - sp->t <= SPIKE_WINDOW_NS)
			v[n++] = sp->size;
	}
	/* A spike arriving right now counts at once: the stall it caused can
	 * then resume keeping the backlog as buffer instead of jumping. */
	if (is_spike(js, js->bucket_max)) {
		if (js->spike_open && n)
			v[n - 1] = v[n - 1] > js->bucket_max ? v[n - 1]
							      : js->bucket_max;
		else
			v[n++] = js->bucket_max;
	}
	if (n < 2)
		return 0;
	qsort(v, n, sizeof(v[0]), cmp_i64);
	return v[n - 2];
}
