#include "tempo.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

bool tempo_init(struct tempo *t, uint32_t rate, size_t channels)
{
	memset(t, 0, sizeof(*t));
	if (!rate || !channels || channels > TEMPO_MAX_CH)
		return false;
	t->ch = channels;
	t->rate = rate;
	t->hop = (int)(rate * 0.032 + 0.5);
	t->ov = (int)(rate * 0.008 + 0.5);
	t->seek = (int)(rate * 0.0075 + 0.5);
	t->step = 1e9 / (double)rate;

	int span = 2 * t->seek + t->hop + t->ov;
	t->xf = malloc(sizeof(float) * (size_t)t->ov);
	t->mono = malloc(sizeof(double) * (size_t)span);
	t->ref = malloc(sizeof(double) * (size_t)t->ov);
	bool ok = t->xf && t->mono && t->ref;
	for (size_t c = 0; c < channels && ok; c++) {
		t->tail[c] = calloc((size_t)t->ov, sizeof(float));
		t->fifo[c] = calloc((size_t)t->hop, sizeof(float));
		t->seg[c] = calloc((size_t)span, sizeof(float));
		ok = t->tail[c] && t->fifo[c] && t->seg[c];
	}
	if (!ok) {
		tempo_free(t);
		return false;
	}
	for (int i = 0; i < t->ov; i++)
		t->xf[i] = (float)(0.5 - 0.5 * cos(M_PI * (i + 0.5) / t->ov));
	return true;
}

void tempo_free(struct tempo *t)
{
	free(t->xf);
	free(t->mono);
	free(t->ref);
	for (size_t c = 0; c < TEMPO_MAX_CH; c++) {
		free(t->tail[c]);
		free(t->fifo[c]);
		free(t->seg[c]);
	}
	memset(t, 0, sizeof(*t));
}

void tempo_reset(struct tempo *t)
{
	t->active = false;
	t->fifo_len = 0;
	t->fifo_pos = 0;
}

static void start(struct tempo *t, tempo_read_fn rd, void *ctx, double m)
{
	/* a virtual previous stretch that ends exactly at m, so the first
	 * join matches perfectly and entering stretch mode is inaudible */
	rd(ctx, m, (size_t)t->ov, t->tail);
	t->prev_pos = m - t->hop * t->step;
	t->nom = m;
	t->fifo_len = 0;
	t->fifo_pos = 0;
	t->active = true;
}

static void produce(struct tempo *t, tempo_read_fn rd, void *ctx, double speed)
{
	const int ov = t->ov, hop = t->hop, seek = t->seek;
	const int span = 2 * seek + hop + ov;
	double base = t->nom - seek * t->step;
	rd(ctx, base, (size_t)span, t->seg);

	for (int i = 0; i < span; i++) {
		double v = 0.0;
		for (size_t c = 0; c < t->ch; c++)
			v += t->seg[c][i];
		t->mono[i] = v;
	}
	for (int i = 0; i < ov; i++) {
		double v = 0.0;
		for (size_t c = 0; c < t->ch; c++)
			v += t->tail[c][i];
		t->ref[i] = v;
	}

	/* normalized cross-correlation against the natural continuation;
	 * the nominal offset wins ties (silence) */
	int best_k = seek;
	double best = -1e300;
	{
		double x = 0.0, e = 0.0;
		for (int i = 0; i < ov; i++) {
			x += t->ref[i] * t->mono[seek + i];
			e += t->mono[seek + i] * t->mono[seek + i];
		}
		best = x / sqrt(e + 1e-12);
	}
	double e = 0.0;
	for (int i = 0; i < ov; i++)
		e += t->mono[i] * t->mono[i];
	for (int k = 0; k <= 2 * seek; k++) {
		if (k > 0) {
			double out_v = t->mono[k - 1];
			double in_v = t->mono[k + ov - 1];
			e += in_v * in_v - out_v * out_v;
			if (e < 0.0)
				e = 0.0;
		}
		if (k == seek)
			continue;
		double x = 0.0;
		const double *mk = t->mono + k;
		for (int i = 0; i < ov; i++)
			x += t->ref[i] * mk[i];
		double sc = x / sqrt(e + 1e-12);
		if (sc > best) {
			best = sc;
			best_k = k;
		}
	}

	for (size_t c = 0; c < t->ch; c++) {
		const float *s = t->seg[c] + best_k;
		float *f = t->fifo[c];
		for (int i = 0; i < ov; i++)
			f[i] = t->tail[c][i] * (1.0f - t->xf[i]) + s[i] * t->xf[i];
		memcpy(f + ov, s + ov, sizeof(float) * (size_t)(hop - ov));
		memcpy(t->tail[c], s + hop, sizeof(float) * (size_t)ov);
	}
	t->prev_pos = base + best_k * t->step;
	t->nom += hop * t->step * speed;
	t->fifo_len = hop;
	t->fifo_pos = 0;
	t->hops++;
}

void tempo_render(struct tempo *t, tempo_read_fn rd, void *ctx, double *m,
		  double speed, float **out, size_t n)
{
	bool want = fabs(speed - 1.0) > TEMPO_UNITY_EPS;
	size_t done = 0;
	float *o[TEMPO_MAX_CH];

	if (!t->active) {
		if (!want) {
			rd(ctx, *m, n, out);
			*m += (double)n * t->step;
			return;
		}
		start(t, rd, ctx, *m);
	}

	while (done < n) {
		int avail = t->fifo_len - t->fifo_pos;
		if (avail == 0) {
			if (!want) {
				/* leave stretch mode: the pending tail is the
				 * natural continuation, so plain reading from
				 * there joins without a seam */
				double p = t->prev_pos + t->hop * t->step;
				for (size_t c = 0; c < t->ch; c++)
					o[c] = out[c] + done;
				rd(ctx, p, n - done, o);
				*m = p + (double)(n - done) * t->step;
				t->active = false;
				return;
			}
			produce(t, rd, ctx, speed);
			avail = t->fifo_len;
		}
		size_t take = (size_t)avail < n - done ? (size_t)avail : n - done;
		for (size_t c = 0; c < t->ch; c++)
			memcpy(out[c] + done, t->fifo[c] + t->fifo_pos,
			       sizeof(float) * take);
		t->fifo_pos += (int)take;
		done += take;
	}
	*m = t->nom - (double)(t->fifo_len - t->fifo_pos) * t->step * speed;
}
