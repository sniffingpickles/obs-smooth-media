#include "sm-internal.h"
#include "tempo.h"

#include <math.h>
#include <string.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#define FADE_SAMPLES_MS     3
#define START_ANYWAY_NS     SM_SEC(3)
#define START_SETTLE_NS     SM_MS(200) /* let the connect burst drain */
#define RESUME_SETTLE_NS    SM_MS(300) /* let a backlog burst land */
#define LONG_STALL_NS       SM_SEC(1)  /* stalls this long settle first */
#define VIDEO_STARVE_NS     SM_MS(1000) /* video this far behind audio */
#define POST_STALL_HOLD_NS  SM_SEC(5)  /* no catch-up right after a stall */
#define CONCEAL_AHEAD_NS    SM_MS(100) /* > the time-stretcher's read-ahead */
#define HICCUP_MIN_SHIFT_NS SM_MS(80) /* > libobs TS_SMOOTHING_THRESHOLD */
#define RATE_SLEW_PER_BLOCK 0.002
#define CTRL_DEADBAND_S     0.020
#define CTRL_KP             0.25
#define CTRL_KI             0.02
#define CTRL_I_RANGE_S      0.150
#define CTRL_I_MAX          0.01
#define MAX_SLOWDOWN        0.03
#define MAX_SLOWDOWN_STRETCH 0.05 /* with pitch kept */
#define TARGET_FALL_MIN     0.05 /* keep_pd's fall without catch-up */

struct sm_out {
	struct smooth_media_source *s;
	bool started;
	enum sm_play_state play;
	double m;         /* media time at the start of the next block */
	int64_t t_base;   /* system time of output sample 0 */
	int64_t samples;  /* output samples since t_base */
	double rate;
	double integ;
	bool emit_audio;
	int64_t first_data_t;
	int64_t stall_t;
	int64_t data_back_t; /* data reappeared during the current stall */
	int64_t hold_t;      /* no catch-up before this time */
	/* The latency target as far as jumps are concerned: it follows a rising
	 * target at once but a falling one only at the catch-up speed. */
	double keep_pd;
	int64_t log_t;
	enum obs_media_state media_state;

	float *buf[AUDIO_RING_MAX_CH];
	size_t buf_cap;
	float last[AUDIO_RING_MAX_CH];
	float ramp_from[AUDIO_RING_MAX_CH];
	int ramp_left;
	int fade_pos;
	int fade_len;
	uint64_t concealed;

	struct tempo tempo;
	bool tempo_ok;
	bool keep_pitch;
};

struct sm_snapshot {
	bool a_pres, v_pres;
	bool floor_valid;
	int64_t floor;
	int64_t jitter;
	int64_t spike; /* repeated latency spikes: see jitter_spike_level */
	/* Buffer for the jitter alone: enough to resume a stall, and playback
	 * slows down below it. */
	int64_t base_buf;
	int64_t base_pd;
	/* Buffer for the spikes too: playback catches up or jumps to live
	 * only above it. In between it plays at normal speed, keeping the
	 * backlog that stalls left as protection against the next spike. */
	int64_t target_buf;
	int64_t target_pd;
	int64_t a_front, v_front;
	int64_t vdur;
};

static int64_t t_out(const struct sm_out *o)
{
	return o->t_base + o->samples * 1000000000LL / o->s->out_rate;
}

static void rebase(struct sm_out *o)
{
	int64_t rate = o->s->out_rate;
	if (o->samples > rate * 3600) {
		int64_t secs = o->samples / rate;
		o->t_base += secs * 1000000000LL;
		o->samples -= secs * rate;
	}
}

/* Caller holds data_mx and ring_mx. */
static void snapshot(struct smooth_media_source *s, const struct sm_tuning *t,
		     int64_t now, double m, struct sm_snapshot *ss)
{
	ss->a_front = audio_ring_frontier(&s->ring);
	ss->v_front = unit_track_frontier(&s->vtrack);
	ss->a_pres = s->has_audio &&
		     (now - s->last_audio_arrival < SM_PRESENCE_NS ||
		      (ss->a_front != INT64_MIN && (double)ss->a_front > m));
	ss->v_pres = s->has_video &&
		     (now - s->last_video_arrival < SM_PRESENCE_NS ||
		      (ss->v_front != INT64_MIN && (double)ss->v_front > m));
	ss->floor_valid = s->js.floor_valid;
	ss->floor = jitter_floor_at(&s->js, now);
	jitter_tick(&s->js, now);
	ss->jitter = t->adaptive ? jitter_quantile(&s->js, 0.8) : 0;
	/* When the link keeps holding data back and releasing it in bursts,
	 * buffer for the spikes too (up to the maximum), so the next one is
	 * ridden out instead of stalling and skipping to live again. */
	ss->spike = t->adaptive ? jitter_spike_level(&s->js, now) : 0;
	int64_t need = ss->jitter > ss->spike ? ss->jitter : ss->spike;
	int64_t lo = SM_MS(t->buffer_ms);
	int64_t hi = SM_MS(t->max_buffer_ms);
	if (hi < lo)
		hi = lo;
	ss->base_buf = sm_clamp64(lo + ss->jitter, lo, hi);
	ss->base_pd = SM_AUDIO_LEAD + ss->base_buf;
	ss->target_buf = sm_clamp64(lo + need, lo, hi);
	ss->target_pd = SM_AUDIO_LEAD + ss->target_buf;
	ss->vdur = s->video_frame_dur > 0 ? s->video_frame_dur : SM_MS(33);
}

static bool can_play_at(const struct sm_snapshot *ss, double x)
{
	bool a_ok = !ss->a_pres || (double)ss->a_front > x + (double)SM_MS(20);
	bool v_ok = !ss->v_pres || (double)ss->v_front > x;
	return (ss->a_pres || ss->v_pres) && a_ok && v_ok;
}

/* A starved uplink often carries the small audio packets but not the
 * pictures. With plenty of audio buffered and the video far behind it, play
 * on with the audio and let the picture catch up, instead of keeping both
 * silent while waiting for video. */
static bool audio_led(const struct sm_snapshot *ss, double m)
{
	if (!ss->a_pres || !ss->v_pres || ss->a_front == INT64_MIN)
		return false;
	double a = (double)ss->a_front;
	if (a - m < (double)(ss->target_buf + VIDEO_STARVE_NS))
		return false;
	return ss->v_front == INT64_MIN ||
	       (double)ss->v_front < a - (double)VIDEO_STARVE_NS;
}

/* Buffered media past m for the stats: -1 (ms) without the stream, 0 when it
 * is present but nothing is buffered. */
static int64_t ahead_ns(bool pres, int64_t front, double m)
{
	if (!pres)
		return -1000000;
	if (front == INT64_MIN)
		return 0;
	return (int64_t)((double)front - m);
}

static double buffered_ahead(const struct sm_snapshot *ss, double m)
{
	double b = 1e18;
	if (ss->a_pres)
		b = fmin(b, (double)ss->a_front - m);
	if (ss->v_pres)
		b = fmin(b, (double)ss->v_front - m);
	return b;
}

/* Caller holds data_mx and ring_mx. x itself when there is media to play at
 * x, else the start of the next data after it (x when there is none). */
static double data_from(struct smooth_media_source *s,
			const struct sm_snapshot *ss, double x)
{
	if ((ss->a_pres && audio_ring_real_at(&s->ring, (int64_t)x)) ||
	    (ss->v_pres &&
	     unit_track_covers(&s->vtrack, (int64_t)x, 2 * ss->vdur)))
		return x;
	int64_t nxt = INT64_MAX;
	if (ss->a_pres)
		nxt = audio_ring_next_real(&s->ring, (int64_t)x);
	if (ss->v_pres) {
		int64_t vn = unit_track_next_after(&s->vtrack, (int64_t)x);
		if (vn < nxt)
			nxt = vn;
	}
	/* a microsecond inside, as for the hole skip */
	return nxt == INT64_MAX ? x : (double)nxt + (double)SM_US(1);
}

/* hold: slow down if needed but do not catch up (see POST_STALL_HOLD_NS). */
static double controller(struct sm_out *o, double excess_ns, double dt_s,
			 const struct sm_tuning *t, bool hold)
{
	double max_up = (double)t->catchup_pct / 100.0;
	if (max_up <= 0.0) {
		o->integ = 0.0;
		return 1.0;
	}
	/* Slowing down lowers the pitch unless the time-stretcher keeps it, so
	 * without it slowdowns stay gentler than catch-up. */
	double max_down = fmin(o->keep_pitch ? MAX_SLOWDOWN_STRETCH : MAX_SLOWDOWN,
			       max_up);
	double e = excess_ns / 1e9;
	double ee = e > CTRL_DEADBAND_S    ? e - CTRL_DEADBAND_S
		    : e < -CTRL_DEADBAND_S ? e + CTRL_DEADBAND_S
					   : 0.0;
	if (fabs(e) < CTRL_I_RANGE_S) {
		o->integ += CTRL_KI * ee * dt_s;
		o->integ = fmax(-CTRL_I_MAX, fmin(CTRL_I_MAX, o->integ));
	}
	if (hold && o->integ > 0.0)
		o->integ = 0.0;
	double r = 1.0 + CTRL_KP * ee + o->integ;
	r = fmax(1.0 - max_down, fmin(hold ? 1.0 : 1.0 + max_up, r));
	double d = r - o->rate;
	if (d > RATE_SLEW_PER_BLOCK)
		r = o->rate + RATE_SLEW_PER_BLOCK;
	else if (d < -RATE_SLEW_PER_BLOCK)
		r = o->rate - RATE_SLEW_PER_BLOCK;
	return r;
}

static void ensure_buf(struct sm_out *o, size_t n)
{
	if (n <= o->buf_cap)
		return;
	for (size_t c = 0; c < o->s->out_ch; c++) {
		bfree(o->buf[c]);
		o->buf[c] = bzalloc(n * sizeof(float));
	}
	o->buf_cap = n;
}

/* Marks an audio discontinuity: the previous level ramps to zero while new
 * audio (if any) fades in. */
static void discontinuity(struct sm_out *o)
{
	for (size_t c = 0; c < o->s->out_ch; c++)
		o->ramp_from[c] = o->last[c];
	o->ramp_left = o->fade_len;
	o->fade_pos = 0;
	if (o->tempo_ok)
		tempo_reset(&o->tempo);
}

static void ring_source(void *ctx, double pos, size_t n, float **out)
{
	audio_ring_read(ctx, pos, 1.0, out, n);
}

static void set_media_state(struct sm_out *o, enum obs_media_state st)
{
	if (o->media_state == st)
		return;
	o->media_state = st;
	sm_set_media_state(o->s, st);
}

static bool try_start(struct sm_out *o, int64_t now, const struct sm_tuning *t)
{
	struct smooth_media_source *s = o->s;
	struct sm_snapshot ss;
	bool start = false;
	double m0 = 0.0;

	pthread_mutex_lock(&s->data_mx);
	pthread_mutex_lock(&s->ring_mx);
	snapshot(s, t, now, -1e18, &ss);
	if (ss.floor_valid && (ss.a_front != INT64_MIN || ss.v_front != INT64_MIN)) {
		if (!o->first_data_t)
			o->first_data_t = now;
		ss.a_pres = ss.a_front != INT64_MIN;
		ss.v_pres = ss.v_front != INT64_MIN;
		int64_t fr = ss.a_pres ? ss.a_front : ss.v_front;
		if (ss.a_pres && ss.v_pres && ss.v_front < fr)
			fr = ss.v_front;
		/* Packets buffered while the stream was probed arrive in one
		 * burst, so transit times are not trustworthy until it has
		 * drained; and never start further back than one target
		 * buffer behind the newest data. */
		int64_t t0 = now + SM_AUDIO_LEAD;
		double ideal = (double)(t0 - ss.floor - ss.target_pd);
		double live = (double)(fr - ss.target_buf);
		if (ideal < live)
			ideal = live;
		if (now - o->first_data_t < START_SETTLE_NS) {
			/* wait */
		} else if (can_play_at(&ss, ideal)) {
			m0 = ideal;
			start = true;
		} else if (now - o->first_data_t > START_ANYWAY_NS) {
			m0 = live;
			start = true;
		}
	}
	pthread_mutex_unlock(&s->ring_mx);
	pthread_mutex_unlock(&s->data_mx);

	if (!start)
		return false;
	o->started = true;
	o->play = SM_PLAYING;
	o->m = m0;
	o->t_base = now + SM_AUDIO_LEAD;
	o->samples = 0;
	o->rate = 1.0;
	o->integ = 0.0;
	o->hold_t = 0;
	o->keep_pd = (double)ss.target_pd;
	discontinuity(o);
	SM_LOG(LOG_INFO, "playback started, buffer %lld ms",
	       (long long)(ss.target_buf / 1000000));
	set_media_state(o, OBS_MEDIA_STATE_PLAYING);
	os_atomic_set_bool(&s->notify_started, true);
	return true;
}

/* Renders n samples from o->m and advances o->m when playing. */
static void render(struct sm_out *o, size_t n, bool playing, bool a_pres)
{
	struct smooth_media_source *s = o->s;
	size_t ch = s->out_ch;
	if (playing) {
		size_t real;
		if (o->keep_pitch) {
			bool had = audio_ring_real_at(&s->ring, (int64_t)o->m);
			tempo_render(&o->tempo, ring_source, &s->ring, &o->m,
				     o->rate, o->buf, n);
			real = had ? n : 0;
		} else {
			real = audio_ring_read(&s->ring, o->m, o->rate, o->buf,
					       n);
			o->m += (double)n * o->rate * 1e9 / (double)s->out_rate;
		}
		if (a_pres)
			o->concealed += n - real;
		for (size_t i = 0; i < n && o->fade_pos < o->fade_len; i++) {
			float g = (float)(o->fade_pos + 1) /
				  (float)(o->fade_len + 1);
			for (size_t c = 0; c < ch; c++)
				o->buf[c][i] *= g;
			o->fade_pos++;
		}
	} else {
		for (size_t c = 0; c < ch; c++)
			memset(o->buf[c], 0, n * sizeof(float));
		o->fade_pos = o->fade_len;
	}
	for (size_t i = 0; i < n && o->ramp_left > 0; i++) {
		float g = (float)o->ramp_left / (float)(o->fade_len + 1);
		for (size_t c = 0; c < ch; c++)
			o->buf[c][i] += o->ramp_from[c] * g;
		o->ramp_left--;
	}
	for (size_t c = 0; c < ch; c++)
		o->last[c] = o->buf[c][n - 1];
}

static void log_status(struct sm_out *o, const struct sm_snapshot *ss,
		       int64_t pd, bool debug)
{
	struct smooth_media_source *s = o->s;
	struct sm_stats st;
	pthread_mutex_lock(&s->stats_mx);
	st = s->st;
	pthread_mutex_unlock(&s->stats_mx);
	SM_LOG(LOG_INFO,
	       "%s latency=%lldms target=%lldms jitter=%lldms spikes=%lldms "
	       "abuf=%lldms "
	       "vbuf=%lldms speed=%.3f in=%.0fkbps/%.1ffps stalls=%llu "
	       "jumps=%llu holes=%llu conceal=%llums v[dec=%llu shown=%llu "
	       "late=%llu corrupt=%llu err=%llu %.1fms pipe=%d]%s",
	       o->play == SM_PLAYING ? "playing" : "stalled",
	       (long long)((pd - SM_AUDIO_LEAD) / 1000000),
	       (long long)(ss->target_buf / 1000000),
	       (long long)(ss->jitter / 1000000),
	       (long long)(ss->spike / 1000000),
	       (long long)(ahead_ns(ss->a_pres, ss->a_front, o->m) / 1000000),
	       (long long)(ahead_ns(ss->v_pres, ss->v_front, o->m) / 1000000),
	       o->rate, st.kbps_in, st.fps_in,
	       (unsigned long long)st.stalls, (unsigned long long)st.jumps,
	       (unsigned long long)st.holes_skipped,
	       (unsigned long long)(o->concealed * 1000 / s->out_rate),
	       (unsigned long long)st.v_decoded,
	       (unsigned long long)st.v_presented,
	       (unsigned long long)st.v_late_dropped,
	       (unsigned long long)st.v_corrupt_held,
	       (unsigned long long)st.v_decode_errors, st.v_decode_ms,
	       st.v_pipeline_frames, debug ? " [debug]" : "");
}

/* Produces one output block of n samples at system time T. */
static void block(struct sm_out *o, size_t n, int64_t now,
		  const struct sm_tuning *t)
{
	struct smooth_media_source *s = o->s;
	int64_t T = t_out(o);
	int64_t dur = (int64_t)n * 1000000000LL / s->out_rate;
	struct sm_snapshot ss;
	bool jumped = false, resumed = false, stalled_now = false;
	bool hole_skipped = false;
	double jump_ns = 0.0;
	int64_t stall_len = 0;

	ensure_buf(o, n);

	pthread_mutex_lock(&s->data_mx);
	pthread_mutex_lock(&s->ring_mx);
	snapshot(s, t, now, o->m, &ss);

	double pd = (double)(T - ss.floor) - o->m;
	double excess = pd - (double)ss.target_pd;
	double ideal = o->m + excess;
	double jump_thresh = (double)SM_MS(t->jump_ms);
	/* When the target falls (spikes forgotten, jitter calmed), the extra
	 * buffer goes by catching up, not by a jump: a jump would skip a second
	 * or two of a stream that is playing fine. Only latency above the
	 * slowly falling keep_pd counts toward a jump, and a jump lands there. */
	o->keep_pd = fmax((double)ss.target_pd,
			  o->keep_pd - (double)dur *
					       fmax((double)t->catchup_pct / 100.0,
						    TARGET_FALL_MIN));
	double jump_excess = pd - o->keep_pd;

	bool a_real = ss.a_pres && audio_ring_real_at(&s->ring, (int64_t)o->m);
	bool v_real = ss.v_pres &&
		      unit_track_covers(&s->vtrack, (int64_t)o->m, 2 * ss.vdur);
	bool exhausted = (!ss.a_pres || (double)ss.a_front <= o->m) &&
			 (!ss.v_pres || (double)ss.v_front <= o->m);

	int64_t nxt = INT64_MAX;
	if (!a_real && !v_real) {
		if (ss.a_pres)
			nxt = audio_ring_next_real(&s->ring, (int64_t)o->m);
		if (ss.v_pres) {
			int64_t vn = unit_track_next_after(&s->vtrack,
							   (int64_t)o->m);
			if (vn < nxt)
				nxt = vn;
		}
	}

	/* The snapshot that decides jumps and resumes: without the video when
	 * it is starved (see audio_led). */
	struct sm_snapshot ps = ss;
	if (a_real && audio_led(&ss, o->m))
		ps.v_pres = false;

	if (o->play == SM_PLAYING) {
		if (exhausted || (!a_real && !v_real &&
				  (nxt == INT64_MAX ||
				   (double)nxt - o->m > (double)SM_HOLE_PLAY_NS))) {
			o->play = SM_STALLED;
			o->stall_t = now;
			o->data_back_t = 0;
			stalled_now = true;
		} else if (a_real || v_real) {
			if (jump_thresh > 0 && jump_excess > jump_thresh &&
			    can_play_at(&ps, o->m + jump_excess)) {
				o->m += jump_excess;
				jumped = true;
				jump_ns = jump_excess;
				o->integ = 0.0;
				o->rate = 1.0;
			} else {
				/* catch up above the full target, slow down
				 * below the base one, hold speed in between */
				double err = excess;
				if (err < 0.0) {
					double below = pd - (double)ss.base_pd;
					err = below < 0.0 ? below : 0.0;
				}
				o->rate = controller(o, err, (double)dur / 1e9,
						     t, now < o->hold_t);
			}
		}
		/* else: a short hole, play through it */
	} else if (o->play == SM_STALLED) {
		/* The stall already broke continuity, so coming back at the
		 * live edge costs nothing extra; replaying the backlog would
		 * leave latency raised for many seconds of catch-up. */
		double resume_thresh = jump_thresh;
		double small = fmax((double)SM_MS(250), (double)ss.target_buf);
		if (resume_thresh > 0 && small < resume_thresh)
			resume_thresh = small;
		/* The last frame still covers m for a moment after a stall
		 * begins, so count data as back only once there is some past
		 * m; otherwise the settling below would start with the stall
		 * and the first block of a reconnect burst would pick the
		 * jump target. */
		if ((a_real || v_real) && !exhausted) {
			/* Data is back. Held-back data usually lands in one
			 * burst, so when far behind give it a moment to
			 * reach the live edge and jump there; otherwise jump
			 * as close to live as the data allows. */
			if (!o->data_back_t)
				o->data_back_t = now;
			bool behind = resume_thresh > 0 &&
				      excess > resume_thresh;
			double buffered = buffered_ahead(&ps, o->m);
			/* After a long stall (an outage, a reconnect) the
			 * backlog lands in a burst; pick the jump target once
			 * it has, or the next blocks jump again and play
			 * slivers of stale audio in between. */
			bool settled = now - o->stall_t < LONG_STALL_NS ||
				       now - o->data_back_t >= RESUME_SETTLE_NS;
			/* After a reconnect the new data starts after a gap,
			 * and a target raised for spikes can reach back into
			 * it. Playing from inside the gap would keep the
			 * frozen picture up until playback reached the data,
			 * paying for the buffer in freeze time. Land on the
			 * data instead, once it holds the jitter buffer; the
			 * buffer for spikes comes back from later stalls. */
			double land = data_from(s, &ps, ideal);
			bool land_ok = land == ideal ||
				       buffered_ahead(&ps, land) >=
					       (double)ss.base_buf;
			if (behind && settled && land_ok &&
			    can_play_at(&ps, land)) {
				jump_ns = land - o->m;
				o->m = land;
				jumped = true;
				resumed = true;
			} else if (behind && settled &&
				   now - o->data_back_t >= RESUME_SETTLE_NS) {
				double to = data_from(
					s, &ps,
					o->m + buffered - (double)ss.target_buf);
				if (to > o->m + (double)SM_MS(20)) {
					if (buffered_ahead(&ps, to) >=
					    (double)ss.base_buf) {
						jump_ns = to - o->m;
						o->m = to;
						jumped = true;
						resumed = true;
					}
				} else if (buffered >= (double)ss.base_buf) {
					resumed = true;
				}
			} else if (!behind &&
				   buffered >= (double)ss.base_buf) {
				/* the jitter buffer is enough to go on; more
				 * for spikes comes from the stalls themselves */
				resumed = true;
			}
		} else if (nxt != INT64_MAX) {
			/* Stuck in a hole: SRT and RTMP deliver in order, so
			 * it never fills. Move to the next data and let the
			 * resume rule above wait there for enough buffer;
			 * waiting here instead only lets latency pile up
			 * while late data keeps raising the target. Land a
			 * microsecond inside it, so rounding can never leave
			 * m just short of it, skipping to the same spot
			 * forever. */
			o->m = (double)nxt + (double)SM_US(1);
			hole_skipped = true;
		}
		if (resumed) {
			o->play = SM_PLAYING;
			o->rate = 1.0;
			o->integ = 0.0;
			stall_len = now - o->stall_t;
			/* An underrun means the data came later than the
			 * buffer allowed for, and the latency the stall added
			 * is the margin that was missing. The jitter estimate
			 * needs a few seconds to see it, so do not hand it
			 * back by catching up in the meantime. */
			if (!jumped)
				o->hold_t = now + POST_STALL_HOLD_NS;
		}
	}

	bool playing = o->play == SM_PLAYING;
	bool keep_pitch = t->keep_pitch && o->tempo_ok;
	if (keep_pitch != o->keep_pitch) {
		o->keep_pitch = keep_pitch;
		if (playing)
			discontinuity(o);
	}
	if (jumped || resumed || stalled_now)
		discontinuity(o);
	double m_start = o->m;
	if (playing && ss.a_pres) {
		/* If playback runs past the newest audio, continue it rather
		 * than play silence. The time-stretcher reads further ahead
		 * than the block. */
		bool stretch = o->keep_pitch &&
			       (o->tempo.active ||
				fabs(o->rate - 1.0) > TEMPO_UNITY_EPS);
		double ahead = stretch ? (double)CONCEAL_AHEAD_NS
				       : (double)SM_MS(1);
		audio_ring_conceal_to(&s->ring,
				      o->m + (double)dur * o->rate + ahead);
	}
	render(o, n, playing, ss.a_pres);
	audio_ring_set_read(&s->ring, o->m);
	double seg_rate = playing ? (o->m - m_start) / (double)dur : 0.0;
	audio_ring_discard_before(&s->ring, o->m - (double)SM_MS(200));
	unit_track_prune(&s->vtrack, (int64_t)o->m);
	pthread_mutex_unlock(&s->ring_mx);
	pthread_mutex_unlock(&s->data_mx);

	if (ss.a_pres)
		o->emit_audio = true;
	if (o->emit_audio) {
		struct obs_source_audio a = {0};
		for (size_t c = 0; c < s->out_ch; c++)
			a.data[c] = (const uint8_t *)o->buf[c];
		a.frames = (uint32_t)n;
		a.samples_per_sec = s->out_rate;
		a.speakers = s->out_speakers;
		a.format = AUDIO_FORMAT_FLOAT_PLANAR;
		a.timestamp = (uint64_t)T;
		obs_source_output_audio(s->source, &a);
	}

	pthread_mutex_lock(&s->clock_mx);
	media_clock_append(&s->clock, T, T + dur, (int64_t)m_start, seg_rate);
	s->play = o->play;
	s->stall_since = playing ? 0 : o->stall_t;
	pthread_mutex_unlock(&s->clock_mx);
	o->samples += (int64_t)n;
	rebase(o);

	pthread_mutex_lock(&s->stats_mx);
	s->st.play = o->play;
	s->st.latency_ns = (int64_t)pd - SM_AUDIO_LEAD;
	s->st.target_ns = ss.target_buf;
	s->st.jitter_ns = ss.jitter;
	s->st.spike_ns = ss.spike;
	s->st.abuf_ns = ahead_ns(ss.a_pres, ss.a_front, o->m);
	s->st.vbuf_ns = ahead_ns(ss.v_pres, ss.v_front, o->m);
	s->st.speed = playing ? o->rate : 0.0;
	if (stalled_now)
		s->st.stalls++;
	if (resumed)
		s->st.stall_ns_total += stall_len;
	if (jumped) {
		s->st.jumps++;
		s->st.jump_ns_total += (int64_t)jump_ns;
	}
	if (hole_skipped)
		s->st.holes_skipped++;
	s->st.audio_concealed_ms = o->concealed * 1000 / s->out_rate;
	pthread_mutex_unlock(&s->stats_mx);

	if (stalled_now) {
		SM_LOG(LOG_INFO, "stalled: %s (latency %lld ms)",
		       exhausted ? "no data" : "hole in stream",
		       (long long)((pd - SM_AUDIO_LEAD) / 1e6));
		set_media_state(o, OBS_MEDIA_STATE_BUFFERING);
	}
	if (resumed) {
		SM_LOG(LOG_INFO, "resumed after %lld ms%s",
		       (long long)(stall_len / 1000000),
		       jumped ? " (jumped to live)" : "");
		set_media_state(o, OBS_MEDIA_STATE_PLAYING);
	} else if (jumped) {
		SM_LOG(LOG_INFO, "jumped %lld ms forward to live",
		       (long long)(jump_ns / 1e6));
	}

	int64_t log_every = t->debug ? SM_SEC(1) : SM_SEC(10);
	if (now - o->log_t >= log_every) {
		o->log_t = now;
		log_status(o, &ss, (int64_t)pd, t->debug);
	}
}

void *sm_output_thread(void *data)
{
	struct smooth_media_source *s = data;
	os_set_thread_name("smooth-media: output");
#ifdef _WIN32
	/* Audio is handed to OBS only SM_AUDIO_LEAD ahead, so a wakeup that
	 * late costs a gap (see below). On a machine whose cores are all busy
	 * (a game, encoders) a normal-priority thread can wait that long; this
	 * one wakes every 10 ms for a moment's work, so run it above them. */
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
#endif

	struct sm_out o = {0};
	o.s = s;
	o.rate = 1.0;
	o.fade_len = (int)(s->out_rate * FADE_SAMPLES_MS / 1000);
	o.tempo_ok = tempo_init(&o.tempo, s->out_rate, s->out_ch);
	if (!o.tempo_ok)
		SM_LOG(LOG_WARNING, "time-stretch unavailable; speed changes "
				    "will shift pitch");
	o.media_state = OBS_MEDIA_STATE_OPENING;
	sm_set_media_state(s, OBS_MEDIA_STATE_OPENING);
	const size_t block_n = s->out_rate / 100;

	int64_t next = sm_now();
	while (!os_atomic_load_bool(&s->stop)) {
		next += SM_OUT_BLOCK_NS;
		int64_t now = sm_now();
		if (now - next > SM_MS(100))
			next = now;
		os_sleepto_ns((uint64_t)next);
		now = sm_now();

		struct sm_tuning t;
		sm_get_tuning(s, &t);

		if (!o.started && !try_start(&o, now, &t))
			continue;

		/* A late wakeup must never hand OBS audio for the past: move
		 * the timeline forward instead (far enough that libobs does
		 * not smooth the jump away), keeping latency unchanged. */
		int64_t T = t_out(&o);
		if (T < now + SM_MS(5)) {
			int64_t shift = now + SM_AUDIO_LEAD - T;
			if (shift < HICCUP_MIN_SHIFT_NS)
				shift = HICCUP_MIN_SHIFT_NS;
			o.t_base += shift;
			if (o.play == SM_PLAYING)
				o.m += (double)shift * o.rate;
			discontinuity(&o);
			if (t.debug)
				SM_LOG(LOG_INFO,
				       "output thread woke late; timeline "
				       "moved %lld ms",
				       (long long)(shift / 1000000));
		}

		while (!os_atomic_load_bool(&s->stop)) {
			T = t_out(&o);
			int64_t want = now + SM_AUDIO_LEAD - T;
			if (want <= 0)
				break;
			size_t n = (size_t)((want * (int64_t)s->out_rate +
					     999999999LL) /
					    1000000000LL);
			if (n > block_n)
				n = block_n;
			if (n == 0)
				n = 1;
			block(&o, n, now, &t);
		}
	}

	for (size_t c = 0; c < AUDIO_RING_MAX_CH; c++)
		bfree(o.buf[c]);
	if (o.tempo_ok)
		tempo_free(&o.tempo);
	return NULL;
}
