#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Media-timestamped PCM store for decoded audio, already converted to the
 * OBS mix format (float planar, OBS sample rate and channel count).
 *
 * Every sample has a fixed absolute index k on one media axis:
 *   media_time(k) = base_m + k * 1e9 / rate
 * Writes snap to the running end when their timestamp is within a small
 * tolerance (encoder timestamp jitter) and trim overlaps. Short gaps (lost
 * packets) are concealed by repeating the last pitch period, fading to
 * silence over 80 ms and crossfading into the audio that follows. "Runs" record which index
 * ranges hold real decoded audio, so the player can tell a hole from data.
 * When heavy loss leaves more holes than the run list holds, the smallest
 * hole is closed (its concealment then plays as if it were real), so real
 * audio near the read position is never forgotten.
 *
 * Playback can also run past the newest data when it arrives late but in
 * order (an SRT or RTMP burst). The player then has the audio continued with
 * the same concealment (audio_ring_conceal_to). It is a stand-in: it is not
 * a run, and the late audio replaces it, crossfaded at the read position the
 * player reports (audio_ring_set_read) if the stand-in was already heard.
 *
 * Reading interpolates at any fractional position and speed (4-point Hermite),
 * which is how playback speed changes are rendered.
 *
 * Not thread-safe on its own; the owner serializes access.
 */
#define AUDIO_RING_MAX_CH   8
#define AUDIO_RING_MAX_RUNS 256

struct audio_ring_run {
	int64_t b; /* first index */
	int64_t e; /* one past last index */
};

struct audio_ring {
	float *data[AUDIO_RING_MAX_CH];
	size_t channels;
	int64_t cap; /* frames */
	uint32_t rate;

	bool anchored;
	int64_t base_m; /* media time of index 0 */
	int64_t first;  /* oldest stored index */
	int64_t end;    /* one past newest stored index */

	struct audio_ring_run runs[AUDIO_RING_MAX_RUNS];
	size_t nruns;

	/* packet-loss concealment scratch */
	float *plc_ext[AUDIO_RING_MAX_CH];

	/* stand-in past the newest data (see audio_ring_conceal_to) */
	bool ext_on;      /* [ext_from, end) holds it */
	bool ext_heard;   /* playback read into it: join the late audio */
	int64_t ext_b;    /* it repeats the audio just before this index */
	int64_t ext_p;    /* with this period */
	int64_t ext_from; /* the real data ends here */
	int64_t read_k;   /* next index playback reads */

	/* counters */
	uint64_t gaps_filled;
	uint64_t overlaps_trimmed;
	uint64_t frames_dropped;
	uint64_t repositions;
	uint64_t holes_closed; /* run list full: smallest hole closed */
	uint64_t underruns;    /* playback heard a stand-in */
};

bool audio_ring_init(struct audio_ring *r, uint32_t rate, size_t channels,
		     double seconds);
void audio_ring_free(struct audio_ring *r);
/* Drops all audio; keeps the media axis anchor so positions stay valid. */
void audio_ring_clear(struct audio_ring *r);

double audio_ring_pos_of(const struct audio_ring *r, double m);
double audio_ring_time_of(const struct audio_ring *r, double k);

/* Stores `frames` samples whose first sample plays at media time m. */
void audio_ring_write(struct audio_ring *r, int64_t m,
		      const float *const *planes, size_t frames);

/* Media time one past the newest real sample, or INT64_MIN when empty. */
int64_t audio_ring_frontier(const struct audio_ring *r);
/* True when media time m falls inside real (not zero-filled) audio. */
bool audio_ring_real_at(const struct audio_ring *r, int64_t m);
/* Start of the first real run that begins after m, or INT64_MAX. */
int64_t audio_ring_next_real(const struct audio_ring *r, int64_t m);

/* Renders `n` output samples starting at media time m, stepping `speed`
 * input samples per output sample. Samples outside the stored range read as
 * silence. Returns how many output samples landed on real audio. */
size_t audio_ring_read(const struct audio_ring *r, double m, double speed,
		       float **out, size_t n);

/* Forgets audio that ends before media time m (keeps a few samples of
 * interpolation history). */
void audio_ring_discard_before(struct audio_ring *r, double m);

/* Playback will read up to media time m_end. If the data ends before that,
 * continues it with concealment (at most 80 ms, after which it is silent)
 * until audio arrives to replace it. */
void audio_ring_conceal_to(struct audio_ring *r, double m_end);
/* Media time playback reads next, for joining late audio to a stand-in. */
void audio_ring_set_read(struct audio_ring *r, double m);
