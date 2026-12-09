#include "audio-ring.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define FADE_MS 3

static int64_t ring_idx(const struct audio_ring *r, int64_t k)
{
	int64_t i = k % r->cap;
	return i < 0 ? i + r->cap : i;
}

bool audio_ring_init(struct audio_ring *r, uint32_t rate, size_t channels,
		     double seconds)
{
	memset(r, 0, sizeof(*r));
	if (!rate || !channels || channels > AUDIO_RING_MAX_CH || seconds <= 0.0)
		return false;
	r->rate = rate;
	r->channels = channels;
	r->cap = (int64_t)(rate * seconds);
	for (size_t c = 0; c < channels; c++) {
		r->data[c] = calloc((size_t)r->cap, sizeof(float));
		r->plc_ext[c] = calloc(1024, sizeof(float));
		if (!r->data[c] || !r->plc_ext[c]) {
			audio_ring_free(r);
			return false;
		}
	}
	return true;
}

void audio_ring_free(struct audio_ring *r)
{
	for (size_t c = 0; c < AUDIO_RING_MAX_CH; c++) {
		free(r->data[c]);
		free(r->plc_ext[c]);
	}
	memset(r, 0, sizeof(*r));
}

void audio_ring_clear(struct audio_ring *r)
{
	r->first = r->end;
	r->nruns = 0;
	r->ext_on = r->ext_heard = false;
}

double audio_ring_pos_of(const struct audio_ring *r, double m)
{
	return (m - (double)r->base_m) * (double)r->rate / 1e9;
}

double audio_ring_time_of(const struct audio_ring *r, double k)
{
	return (double)r->base_m + k * 1e9 / (double)r->rate;
}

static void reposition(struct audio_ring *r, int64_t k)
{
	r->first = r->end = k;
	r->nruns = 0;
	r->ext_heard = false;
	r->repositions++;
}

static void add_run(struct audio_ring *r, int64_t b, int64_t e)
{
	if (r->nruns && r->runs[r->nruns - 1].e == b) {
		r->runs[r->nruns - 1].e = e;
		return;
	}
	if (r->nruns == AUDIO_RING_MAX_RUNS) {
		/* Out of slots: close the smallest hole. It is already filled
		 * with concealment; dropping the oldest run instead would hide
		 * real audio at the read position and stall playback. */
		size_t best = 0;
		int64_t gap = INT64_MAX;
		for (size_t i = 0; i + 1 < r->nruns; i++) {
			int64_t g = r->runs[i + 1].b - r->runs[i].e;
			if (g < gap) {
				gap = g;
				best = i;
			}
		}
		r->runs[best].e = r->runs[best + 1].e;
		memmove(&r->runs[best + 1], &r->runs[best + 2],
			sizeof(r->runs[0]) * (r->nruns - best - 2));
		r->nruns--;
		r->holes_closed++;
	}
	r->runs[r->nruns].b = b;
	r->runs[r->nruns].e = e;
	r->nruns++;
}

static void prune_runs(struct audio_ring *r)
{
	size_t drop = 0;
	while (drop < r->nruns && r->runs[drop].e <= r->first)
		drop++;
	if (drop) {
		memmove(&r->runs[0], &r->runs[drop],
			sizeof(r->runs[0]) * (r->nruns - drop));
		r->nruns -= drop;
	}
	if (r->nruns && r->runs[0].b < r->first)
		r->runs[0].b = r->first;
}

static void fade(struct audio_ring *r, int64_t b, int64_t n, bool in)
{
	if (n <= 0)
		return;
	for (int64_t i = 0; i < n; i++) {
		int64_t k = b + i;
		if (k < r->first || k >= r->end)
			continue;
		float g = (float)(i + 1) / (float)(n + 1);
		if (!in)
			g = 1.0f - g;
		int64_t idx = ring_idx(r, k);
		for (size_t c = 0; c < r->channels; c++)
			r->data[c][idx] *= g;
	}
}

/* Packet-loss concealment: estimates the pitch period of the audio just
 * before index b, the period that best repeats itself (2.5-15 ms; 10 ms
 * when nothing does). */
static int64_t plc_period(const struct audio_ring *r, int64_t b)
{
	const int64_t pmin = r->rate / 400, pmax = r->rate * 15 / 1000;
	const int64_t win = r->rate / 100; /* compare 10 ms */
	int64_t fallback = r->rate / 100;
	if (b - r->first < pmax + win)
		return b - r->first > fallback ? fallback : 0;
	double best = 0.3; /* weaker than this: no clear period */
	int64_t best_p = fallback;
	for (int64_t p = pmin; p <= pmax; p++) {
		double x = 0.0, e0 = 0.0, e1 = 0.0;
		for (int64_t i = b - win; i < b; i++) {
			int64_t i0 = ring_idx(r, i), i1 = ring_idx(r, i - p);
			double a = 0.0, c = 0.0;
			for (size_t ch = 0; ch < r->channels; ch++) {
				a += r->data[ch][i0];
				c += r->data[ch][i1];
			}
			x += a * c;
			e0 += a * a;
			e1 += c * c;
		}
		double sc = x / sqrt(e0 * e1 + 1e-12);
		if (sc > best) {
			best = sc;
			best_p = p;
		}
	}
	return best_p;
}

static int64_t plc_gone(const struct audio_ring *r)
{
	return (int64_t)r->rate * 8 / 100;
}

/* Sample i of the concealment that continues the audio before index b with
 * period p: the last period repeated, at full level for 20 ms, fading to
 * silence by 80 ms. */
static float plc_sample(const struct audio_ring *r, size_t c, int64_t b,
			int64_t p, int64_t i)
{
	const int64_t hold = r->rate / 50, gone = plc_gone(r);
	if (i >= gone)
		return 0.0f;
	float g = i < hold ? 1.0f : (float)(gone - i) / (float)(gone - hold);
	int64_t src = b - p + (i % p);
	return r->data[c][ring_idx(r, src < r->first ? r->first : src)] * g;
}

/* Fills [b, e) with concealment. `ext` receives the next `ext_n` samples of
 * the same continuation (unfaded by the gap end) so the caller can crossfade
 * it into the audio that follows. Returns false when there is no history to
 * repeat. */
static bool plc_fill(struct audio_ring *r, int64_t b, int64_t e, float **ext,
		     int64_t ext_n)
{
	int64_t p = plc_period(r, b);
	if (p <= 0)
		return false;
	int64_t total = e - b + ext_n;
	for (int64_t i = 0; i < total; i++) {
		for (size_t c = 0; c < r->channels; c++) {
			float v = plc_sample(r, c, b, p, i);
			if (i < e - b)
				r->data[c][ring_idx(r, b + i)] = v;
			else if (ext)
				ext[c][i - (e - b)] = v;
		}
	}
	return true;
}

/* Playback heard the stand-in up to read_k. Once real audio covers that
 * point, crossfade from the stand-in into it there, where the listener
 * switches from one to the other. */
static void join_heard(struct audio_ring *r)
{
	if (!r->ext_heard)
		return;
	int64_t j = r->read_k;
	if (j >= r->end)
		return; /* the audio has not reached it yet */
	r->ext_heard = false;
	if (j < r->ext_b || r->ext_b - r->ext_p < r->first)
		return;
	int64_t fl = (int64_t)r->rate * FADE_MS / 1000;
	if (fl > r->end - j)
		fl = r->end - j;
	for (int64_t i = 0; i < fl; i++) {
		float g = (float)(i + 1) / (float)(fl + 1);
		int64_t idx = ring_idx(r, j + i);
		for (size_t c = 0; c < r->channels; c++)
			r->data[c][idx] = r->data[c][idx] * g +
					  plc_sample(r, c, r->ext_b, r->ext_p,
						     j + i - r->ext_b) *
						  (1.0f - g);
	}
}

void audio_ring_write(struct audio_ring *r, int64_t m,
		      const float *const *planes, size_t frames)
{
	if (!frames || !r->cap || !planes)
		return;
	if (!r->anchored) {
		r->anchored = true;
		r->base_m = m;
		r->first = r->end = 0;
	}
	/* Take the stand-in back: the real data ends where it began. */
	if (r->ext_on) {
		r->ext_on = false;
		r->end = r->ext_from > r->first ? r->ext_from : r->first;
	}

	int64_t k = llround(audio_ring_pos_of(r, (double)m));
	const int64_t tol = r->rate / 50;              /* 20 ms */
	const int64_t max_gap = (int64_t)r->rate * 2;  /* 2 s */
	const int64_t fade_n = (int64_t)r->rate * FADE_MS / 1000;
	int64_t skip = 0;
	bool fade_in = false;
	/* concealment continuation, crossfaded into the new audio */
	float **ext = r->plc_ext;
	bool xfade = false;

	if (r->end <= r->first) {
		if (k != r->end) {
			r->first = r->end = k;
			r->nruns = 0;
		}
		fade_in = true;
	} else {
		int64_t delta = k - r->end;
		if (delta >= -tol && delta <= tol) {
			k = r->end;
		} else if (delta > tol) {
			if (delta <= max_gap) {
				int64_t xn = fade_n < 1024 ? fade_n : 1024;
				xfade = plc_fill(r, r->end, k, ext, xn);
				if (!xfade) {
					fade(r, r->end - fade_n, fade_n, false);
					for (int64_t z = r->end; z < k; z++) {
						int64_t idx = ring_idx(r, z);
						for (size_t c = 0; c < r->channels;
						     c++)
							r->data[c][idx] = 0.0f;
					}
				}
				r->end = k;
				if (r->end - r->first > r->cap)
					r->first = r->end - r->cap;
				r->gaps_filled++;
			} else {
				reposition(r, k);
			}
			fade_in = true;
		} else {
			int64_t overlap = r->end - k;
			if (overlap >= (int64_t)frames) {
				if (overlap > max_gap) {
					reposition(r, k);
					fade_in = true;
				} else {
					r->frames_dropped += frames;
					return;
				}
			} else {
				skip = overlap;
				k = r->end;
				r->overlaps_trimmed++;
			}
		}
	}

	int64_t n = (int64_t)frames - skip;
	for (int64_t i = 0; i < n; i++) {
		int64_t idx = ring_idx(r, k + i);
		for (size_t c = 0; c < r->channels; c++)
			r->data[c][idx] = planes[c] ? planes[c][skip + i] : 0.0f;
	}
	r->end = k + n;
	if (r->end - r->first > r->cap) {
		r->frames_dropped += (uint64_t)(r->end - r->cap - r->first);
		r->first = r->end - r->cap;
	}
	if (fade_in) {
		int64_t fl = n < fade_n ? n : fade_n;
		if (fl > 1024)
			fl = 1024;
		fade(r, k, fl, true);
		if (xfade) {
			for (int64_t i = 0; i < fl; i++) {
				float g = 1.0f - (float)(i + 1) / (float)(fl + 1);
				int64_t idx = ring_idx(r, k + i);
				for (size_t c = 0; c < r->channels; c++)
					r->data[c][idx] += ext[c][i] * g;
			}
		}
	}
	add_run(r, k, k + n);
	prune_runs(r);
	join_heard(r);
}

int64_t audio_ring_frontier(const struct audio_ring *r)
{
	if (!r->nruns)
		return INT64_MIN;
	return (int64_t)audio_ring_time_of(r, (double)r->runs[r->nruns - 1].e);
}

bool audio_ring_real_at(const struct audio_ring *r, int64_t m)
{
	if (!r->nruns)
		return false;
	int64_t k = (int64_t)floor(audio_ring_pos_of(r, (double)m));
	for (size_t i = r->nruns; i > 0; i--) {
		const struct audio_ring_run *run = &r->runs[i - 1];
		if (k >= run->e)
			return false;
		if (k >= run->b)
			return true;
	}
	return false;
}

int64_t audio_ring_next_real(const struct audio_ring *r, int64_t m)
{
	double k = audio_ring_pos_of(r, (double)m);
	for (size_t i = 0; i < r->nruns; i++) {
		if ((double)r->runs[i].b > k)
			return (int64_t)ceil(
				audio_ring_time_of(r, (double)r->runs[i].b));
	}
	return INT64_MAX;
}

static inline float sample_at(const struct audio_ring *r, size_t c, int64_t k)
{
	if (k < r->first || k >= r->end)
		return 0.0f;
	return r->data[c][ring_idx(r, k)];
}

size_t audio_ring_read(const struct audio_ring *r, double m, double speed,
		       float **out, size_t n)
{
	if (!n)
		return 0;
	if (!r->cap || !r->anchored) {
		for (size_t c = 0; c < r->channels; c++)
			memset(out[c], 0, n * sizeof(float));
		return 0;
	}

	double p0 = audio_ring_pos_of(r, m);
	size_t real = 0;
	size_t run = 0;

	for (size_t j = 0; j < n; j++) {
		double p = p0 + (double)j * speed;
		double fl = floor(p);
		int64_t i = (int64_t)fl;
		float f = (float)(p - fl);

		while (run < r->nruns && r->runs[run].e <= i)
			run++;
		if (run < r->nruns && r->runs[run].b <= i)
			real++;

		if (f < 1e-6f) {
			for (size_t c = 0; c < r->channels; c++)
				out[c][j] = sample_at(r, c, i);
		} else {
			for (size_t c = 0; c < r->channels; c++) {
				float ym1 = sample_at(r, c, i - 1);
				float y0 = sample_at(r, c, i);
				float y1 = sample_at(r, c, i + 1);
				float y2 = sample_at(r, c, i + 2);
				float c1 = 0.5f * (y1 - ym1);
				float c2 = ym1 - 2.5f * y0 + 2.0f * y1 -
					   0.5f * y2;
				float c3 = 0.5f * (y2 - ym1) +
					   1.5f * (y0 - y1);
				out[c][j] = ((c3 * f + c2) * f + c1) * f + y0;
			}
		}
	}
	return real;
}

void audio_ring_discard_before(struct audio_ring *r, double m)
{
	int64_t k = (int64_t)floor(audio_ring_pos_of(r, m)) - 8;
	if (k > r->end)
		k = r->end;
	if (k > r->first) {
		r->first = k;
		prune_runs(r);
	}
}

void audio_ring_conceal_to(struct audio_ring *r, double m_end)
{
	if (!r->cap || !r->anchored || !r->nruns || r->end <= r->first)
		return;
	int64_t k_end = (int64_t)ceil(audio_ring_pos_of(r, m_end));
	if (k_end <= r->end)
		return;
	if (!r->ext_on) {
		if (r->runs[r->nruns - 1].e != r->end)
			return;
		/* Playback is still hearing an earlier stand-in (the audio
		 * that came since stops short of the read position): go on
		 * with that one rather than restart at the new end. */
		bool resume = r->ext_heard && r->read_k > r->end &&
			      r->ext_b - r->ext_p >= r->first;
		if (!resume) {
			int64_t p = plc_period(r, r->end);
			if (p <= 0)
				return;
			r->ext_b = r->end;
			r->ext_p = p;
			r->ext_heard = false;
		}
		r->ext_on = true;
		r->ext_from = r->end;
	}
	int64_t lim = r->ext_b + plc_gone(r); /* silent from there on */
	if (k_end > lim)
		k_end = lim;
	if (k_end - r->first > r->cap)
		k_end = r->first + r->cap;
	for (int64_t k = r->end; k < k_end; k++) {
		int64_t idx = ring_idx(r, k);
		for (size_t c = 0; c < r->channels; c++)
			r->data[c][idx] = plc_sample(r, c, r->ext_b, r->ext_p,
						     k - r->ext_b);
	}
	if (k_end > r->end)
		r->end = k_end;
}

void audio_ring_set_read(struct audio_ring *r, double m)
{
	if (!r->anchored)
		return;
	r->read_k = (int64_t)floor(audio_ring_pos_of(r, m));
	if (r->ext_on && !r->ext_heard && r->read_k > r->ext_from) {
		r->ext_heard = true;
		r->underruns++;
	}
}
