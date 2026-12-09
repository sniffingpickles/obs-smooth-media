#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Pitch-preserving playback speed (WSOLA, in the style of SoundTouch's
 * TDStretch): the output is made of 40 ms stretches of untouched source
 * audio, joined with 8 ms crossfades. Each stretch starts where the source
 * best matches the audio the previous stretch would have continued with,
 * searched within +/-7.5 ms of the nominal position. Speeding up skips a
 * little source at every join and slowing down repeats a little, so voices
 * and music keep their pitch.
 *
 * At unity speed it reads the source straight through, and entering or
 * leaving stretch mode is seamless.
 *
 * Positions are media times in ns. The source is read through a callback,
 * one sample per output sample from a (possibly fractional) position.
 */
#define TEMPO_MAX_CH     8
#define TEMPO_UNITY_EPS  1e-4

typedef void (*tempo_read_fn)(void *ctx, double pos, size_t n, float **out);

struct tempo {
	size_t ch;
	uint32_t rate;
	int hop;    /* output samples per stretch */
	int ov;     /* crossfade length */
	int seek;   /* search radius */
	double step; /* ns per sample */

	float *xf; /* ov: fade-in curve */
	float *tail[TEMPO_MAX_CH];
	float *fifo[TEMPO_MAX_CH];
	float *seg[TEMPO_MAX_CH];
	double *mono;
	double *ref;
	int fifo_len;
	int fifo_pos;

	bool active;
	double prev_pos; /* source position of the current stretch */
	double nom;      /* nominal position of the next sample produced */

	uint64_t hops;
};

bool tempo_init(struct tempo *t, uint32_t rate, size_t channels);
void tempo_free(struct tempo *t);
/* Forgets pending audio; the next render starts fresh at its position. */
void tempo_reset(struct tempo *t);

/* Renders n samples at the given speed. *m is the media position of the first
 * output sample on entry and of the next one on return. */
void tempo_render(struct tempo *t, tempo_read_fn rd, void *ctx, double *m,
		  double speed, float **out, size_t n);
