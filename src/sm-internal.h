#pragma once

#include "smooth-media-source.h"

#define SM_LOG(level, format, ...)                              \
	blog(level, "[Smooth Media '%s'] " format,              \
	     obs_source_get_name(s->source), ##__VA_ARGS__)

#define SM_US(x)  ((int64_t)(x) * INT64_C(1000))
#define SM_MS(x)  ((int64_t)(x) * INT64_C(1000000))
#define SM_SEC(x) ((int64_t)(x) * INT64_C(1000000000))

/* Audio leaves this far ahead of the OBS mixer, so a late wakeup of the
 * output thread never makes OBS see late audio (which would make it raise
 * global audio buffering for good). */
#define SM_AUDIO_LEAD   SM_MS(60)
#define SM_OUT_BLOCK_NS SM_MS(10)
/* a stream counts as present while it delivered within this window */
#define SM_PRESENCE_NS  SM_SEC(3)
/* holes shorter than this are played through (silence / held picture) */
#define SM_HOLE_PLAY_NS SM_MS(300)

static inline int64_t sm_now(void)
{
	return (int64_t)os_gettime_ns();
}

static inline int64_t sm_clamp64(int64_t v, int64_t lo, int64_t hi)
{
	return v < lo ? lo : (v > hi ? hi : v);
}

/* sm-input.c */
void *sm_input_thread(void *data);

/* sm-video.c */
void *sm_video_thread(void *data);
void sm_vq_push(struct smooth_media_source *s, struct sm_vpkt *p);
void sm_vq_clear(struct smooth_media_source *s);
void sm_fq_clear(struct smooth_media_source *s);
int64_t sm_tick_interval(void);

/* sm-output.c */
void *sm_output_thread(void *data);
