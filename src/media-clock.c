#include "media-clock.h"

#include <string.h>

void media_clock_reset(struct media_clock *c)
{
	memset(c, 0, sizeof(*c));
}

void media_clock_append(struct media_clock *c, int64_t t0, int64_t t1,
			int64_t m0, double rate)
{
	size_t idx;
	if (c->count < MEDIA_CLOCK_SEGMENTS) {
		idx = (c->head + c->count) % MEDIA_CLOCK_SEGMENTS;
		c->count++;
	} else {
		idx = c->head;
		c->head = (c->head + 1) % MEDIA_CLOCK_SEGMENTS;
	}
	c->segs[idx].t0 = t0;
	c->segs[idx].t1 = t1;
	c->segs[idx].m0 = m0;
	c->segs[idx].rate = rate;
}

bool media_clock_started(const struct media_clock *c)
{
	return c->count > 0;
}

static const struct media_clock_seg *find_seg(const struct media_clock *c,
					      int64_t t)
{
	if (!c->count)
		return NULL;
	for (size_t i = c->count; i > 0; i--) {
		const struct media_clock_seg *s =
			&c->segs[(c->head + i - 1) % MEDIA_CLOCK_SEGMENTS];
		if (s->t0 <= t)
			return s;
	}
	return &c->segs[c->head];
}

int64_t media_clock_at(const struct media_clock *c, int64_t t)
{
	const struct media_clock_seg *s = find_seg(c, t);
	if (!s)
		return 0;
	return s->m0 + (int64_t)((double)(t - s->t0) * s->rate);
}

double media_clock_rate_at(const struct media_clock *c, int64_t t)
{
	const struct media_clock_seg *s = find_seg(c, t);
	return s ? s->rate : 0.0;
}
