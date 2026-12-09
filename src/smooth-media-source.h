#pragma once

/* CMake passes the project version; this is the fallback for other builds */
#ifndef SMOOTH_MEDIA_VERSION
#define SMOOTH_MEDIA_VERSION "2.1.0"
#endif

#include <obs-module.h>
#include <util/platform.h>
#include <util/threading.h>

#include "audio-ring.h"
#include "jitter-stats.h"
#include "media-clock.h"
#include "timeline.h"
#include "unit-track.h"

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4244)
#pragma warning(disable : 4204)
#endif
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
#ifdef _MSC_VER
#pragma warning(pop)
#endif

/*
 * Smooth Media Source 2 — live RTMP/SRT/RIST input built for IRL feeds.
 *
 * Threads:
 *   input   reads the network, watches for stalls, reconnects, maps every
 *           timestamp onto one continuous media axis (timeline.c), decodes
 *           audio into the PCM ring and queues video packets.
 *   video   decodes video just in time ahead of the playout clock.
 *   output  the master clock: emits audio to OBS ~60 ms ahead on a
 *           sample-exact timeline, never starving OBS, and decides stalls,
 *           hole skips, catch-up speed and jumps to live.
 *   OBS render thread (video_tick) picks the frame for the next canvas
 *           frame from the same clock; the source runs unbuffered, so that
 *           frame is shown exactly one tick later. Lip sync is exact by
 *           construction.
 */

struct sm_tuning {
	int buffer_ms;        /* minimum playout buffer */
	int max_buffer_ms;    /* adaptive ceiling */
	bool adaptive;        /* grow the buffer with measured jitter */
	int catchup_pct;      /* max playback speed-up to shed latency */
	int jump_ms;          /* jump to live when this far behind target */
	int stall_timeout_ms; /* no data for this long: reconnect */
	int clear_after_s;    /* clear the picture after this long without data */
	bool hide_corrupt;    /* hold the last good picture on decode damage */
	bool disable_video;
	bool keep_pitch;      /* time-stretch instead of resampling */
	bool debug;
};

struct sm_vpkt {
	AVPacket *pkt;            /* timestamps already on the media axis (ns) */
	AVCodecParameters *par;   /* non-NULL: (re)configure the decoder first */
	bool flush;               /* discontinuity: flush and wait for keyframe */
	struct sm_vpkt *next;
};

struct sm_vframe {
	AVFrame *frame;
	int64_t m;   /* media time */
	int64_t dur; /* nominal duration */
	struct sm_vframe *next;
};

enum sm_play_state {
	SM_IDLE,     /* nothing to play yet */
	SM_PLAYING,
	SM_STALLED,  /* data exhausted: holding picture, emitting silence */
};

struct sm_stats {
	/* connection */
	bool connected;
	uint64_t connects;
	uint64_t disconnects;
	uint64_t epochs;
	uint64_t stream_switches;
	int64_t last_data_ns;
	int64_t bytes_in;
	double kbps_in;
	double fps_in;
	double fps_stream; /* the frame rate the stream declares, 0 if none */
	char vcodec[24];
	char acodec[24];
	int width, height;
	bool hw_active;
	uint32_t in_sample_rate;
	int in_channels;
	int64_t connected_since_ns; /* 0 while not connected */
	int open_failures;          /* failed attempts since the last connect */
	char last_error[96];        /* why the last attempt failed or the
	                             * connection was lost (never the URL) */
	bool unreadable_track;      /* a track FFmpeg cannot demux, e.g. AV1
	                             * over SRT */

	/* playout */
	enum sm_play_state play;
	int64_t latency_ns;  /* playout delay relative to the fastest transit */
	int64_t target_ns;
	int64_t jitter_ns;
	int64_t spike_ns;    /* buffer kept for repeated lag spikes */
	int64_t abuf_ns;     /* audio buffered ahead of the clock */
	int64_t vbuf_ns;     /* video received ahead of the clock */
	double speed;
	uint64_t stalls;
	int64_t stall_ns_total;
	uint64_t jumps;
	int64_t jump_ns_total;
	uint64_t holes_skipped;
	uint64_t audio_concealed_ms;

	/* video */
	uint64_t v_decoded;
	uint64_t v_presented;
	uint64_t v_late_dropped;
	uint64_t v_corrupt_held;
	uint64_t v_decode_errors;
	double v_decode_ms;
	int v_pipeline_frames;
};

struct smooth_media_source {
	obs_source_t *source;

	/* configuration: lifecycle_mx */
	pthread_mutex_t lifecycle_mx;
	char *url;
	char *input_format;
	char *ffmpeg_options;
	bool hw_decode;
	bool close_when_inactive;
	bool engine_running;

	/* live tuning: tuning_mx */
	pthread_mutex_t tuning_mx;
	struct sm_tuning tuning;

	/* engine threads and their immutable copies of the connection setup */
	char *run_url;
	char *run_format;
	char *run_opts;
	bool run_hw;
	volatile bool stop;
	pthread_t input_thread;
	pthread_t video_thread;
	pthread_t output_thread;

	/* OBS mix format */
	uint32_t out_rate;
	size_t out_ch;
	enum speaker_layout out_speakers;

	/* timeline + arrival statistics + stream presence: data_mx */
	pthread_mutex_t data_mx;
	struct timeline tl;
	struct jitter_stats js;
	struct unit_track vtrack;
	bool has_audio; /* audio stream delivering in this session */
	bool has_video;
	int64_t last_audio_arrival;
	int64_t last_video_arrival;
	int64_t video_extra_ns;    /* decode pipeline + presentation lead */
	int64_t video_frame_dur;   /* measured source frame duration */
	int64_t audio_frame_dur;

	/* decoded audio: ring_mx */
	pthread_mutex_t ring_mx;
	struct audio_ring ring;

	/* video packets: vq_mx/vq_cond */
	pthread_mutex_t vq_mx;
	pthread_cond_t vq_cond;
	struct sm_vpkt *vq_head, *vq_tail;
	size_t vq_count;

	/* decoded frames: fq_mx */
	pthread_mutex_t fq_mx;
	struct sm_vframe *fq_head, *fq_tail;
	size_t fq_count;

	/* playout clock: clock_mx */
	pthread_mutex_t clock_mx;
	struct media_clock clock;
	enum sm_play_state play;
	int64_t stall_since;

	/* presenter (render thread only) */
	bool presented_any;
	bool cleared;
	int64_t presented_m;

	/* stats: stats_mx */
	pthread_mutex_t stats_mx;
	struct sm_stats st;

	/* media state for OBS */
	pthread_mutex_t state_mx;
	enum obs_media_state state;
	volatile bool notify_started;
};

/* engine (smooth-engine.c) */
bool sm_engine_start(struct smooth_media_source *s);
void sm_engine_stop(struct smooth_media_source *s);
void sm_present(struct smooth_media_source *s);
void sm_get_tuning(struct smooth_media_source *s, struct sm_tuning *t);
void sm_set_media_state(struct smooth_media_source *s,
			enum obs_media_state state);

/* status for the websocket API */
struct smooth_media_status {
	enum obs_media_state state;
	bool active;
	char *url;
	struct sm_stats st;
};

bool smooth_media_get_status_snapshot(struct smooth_media_source *s,
				      struct smooth_media_status *status);
void smooth_media_status_free(struct smooth_media_status *status);

extern struct obs_source_info smooth_media_source_info;
void smooth_media_register(void);
