#include "sm-internal.h"
#include "sm-props.h"

#include <util/dstr.h>
#include <ctype.h>

/* ------------------------------------------------------------- tuning */

void sm_get_tuning(struct smooth_media_source *s, struct sm_tuning *t)
{
	pthread_mutex_lock(&s->tuning_mx);
	*t = s->tuning;
	pthread_mutex_unlock(&s->tuning_mx);
}

void sm_set_media_state(struct smooth_media_source *s,
			enum obs_media_state state)
{
	pthread_mutex_lock(&s->state_mx);
	s->state = state;
	pthread_mutex_unlock(&s->state_mx);
}

static enum obs_media_state get_media_state(struct smooth_media_source *s)
{
	pthread_mutex_lock(&s->state_mx);
	enum obs_media_state st = s->state;
	pthread_mutex_unlock(&s->state_mx);
	return st;
}

/* ------------------------------------------------------------- engine */

/* Caller holds lifecycle_mx. */
bool sm_engine_start(struct smooth_media_source *s)
{
	sm_engine_stop(s);
	if (!s->url || !*s->url)
		return false;

	struct obs_audio_info oai;
	if (!obs_get_audio_info(&oai) || !oai.samples_per_sec) {
		oai.samples_per_sec = 48000;
		oai.speakers = SPEAKERS_STEREO;
	}
	s->out_rate = oai.samples_per_sec;
	s->out_speakers = oai.speakers;
	s->out_ch = get_audio_channels(oai.speakers);
	if (!s->out_ch || s->out_ch > AUDIO_RING_MAX_CH) {
		s->out_ch = 2;
		s->out_speakers = SPEAKERS_STEREO;
	}

	pthread_mutex_lock(&s->data_mx);
	timeline_reset(&s->tl);
	jitter_reset(&s->js);
	unit_track_reset(&s->vtrack);
	s->has_audio = s->has_video = false;
	s->last_audio_arrival = s->last_video_arrival = 0;
	s->video_extra_ns = SM_MS(40);
	s->video_frame_dur = SM_MS(33);
	s->audio_frame_dur = SM_MS(21);
	pthread_mutex_unlock(&s->data_mx);

	pthread_mutex_lock(&s->ring_mx);
	audio_ring_free(&s->ring);
	bool ring_ok = audio_ring_init(&s->ring, s->out_rate, s->out_ch, 12.0);
	pthread_mutex_unlock(&s->ring_mx);
	if (!ring_ok) {
		SM_LOG(LOG_ERROR, "out of memory for the audio buffer");
		return false;
	}

	pthread_mutex_lock(&s->clock_mx);
	media_clock_reset(&s->clock);
	s->play = SM_IDLE;
	s->stall_since = 0;
	pthread_mutex_unlock(&s->clock_mx);

	pthread_mutex_lock(&s->stats_mx);
	memset(&s->st, 0, sizeof(s->st));
	s->st.speed = 1.0;
	pthread_mutex_unlock(&s->stats_mx);

	s->presented_any = false;
	os_atomic_set_bool(&s->stop, false);

	/* engine-owned copies: the input thread never touches lifecycle_mx,
	 * which sm_engine_stop holds while joining it */
	s->run_url = bstrdup(s->url);
	s->run_format = s->input_format ? bstrdup(s->input_format) : NULL;
	s->run_opts = s->ffmpeg_options ? bstrdup(s->ffmpeg_options) : NULL;
	s->run_hw = s->hw_decode;

	if (pthread_create(&s->output_thread, NULL, sm_output_thread, s) != 0)
		goto fail_out;
	if (pthread_create(&s->video_thread, NULL, sm_video_thread, s) != 0)
		goto fail_video;
	if (pthread_create(&s->input_thread, NULL, sm_input_thread, s) != 0)
		goto fail_input;
	s->engine_running = true;
	return true;

fail_input:
	os_atomic_set_bool(&s->stop, true);
	pthread_join(s->video_thread, NULL);
fail_video:
	os_atomic_set_bool(&s->stop, true);
	pthread_join(s->output_thread, NULL);
fail_out:
	bfree(s->run_url);
	bfree(s->run_format);
	bfree(s->run_opts);
	s->run_url = s->run_format = s->run_opts = NULL;
	SM_LOG(LOG_ERROR, "failed to start playback threads");
	sm_set_media_state(s, OBS_MEDIA_STATE_ERROR);
	return false;
}

/* Caller holds lifecycle_mx. */
void sm_engine_stop(struct smooth_media_source *s)
{
	if (!s->engine_running)
		return;
	os_atomic_set_bool(&s->stop, true);
	pthread_mutex_lock(&s->vq_mx);
	pthread_cond_broadcast(&s->vq_cond);
	pthread_mutex_unlock(&s->vq_mx);
	pthread_join(s->input_thread, NULL);
	pthread_join(s->video_thread, NULL);
	pthread_join(s->output_thread, NULL);
	s->engine_running = false;
	bfree(s->run_url);
	bfree(s->run_format);
	bfree(s->run_opts);
	s->run_url = s->run_format = s->run_opts = NULL;
	sm_vq_clear(s);
	sm_fq_clear(s);
	sm_set_media_state(s, OBS_MEDIA_STATE_STOPPED);
}

/* ------------------------------------------------------------ settings */

static const char *sm_get_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return obs_module_text("SmoothMediaSource");
}

/* Custom source icons arrived in OBS 32.2. OBS frees the returned path. */
#if LIBOBS_API_MAJOR_VER > 32 || \
	(LIBOBS_API_MAJOR_VER == 32 && LIBOBS_API_MINOR_VER >= 2)
#define SM_CUSTOM_ICON 1
static const char *icon_path(const char *file)
{
	char *rel = obs_module_file(file);
	char *abs = rel ? os_get_abs_path_ptr(rel) : NULL;
	bfree(rel);
	return abs;
}

static const char *sm_dark_icon(void *type_data)
{
	UNUSED_PARAMETER(type_data);
	return icon_path("icons/source-dark.svg");
}

static const char *sm_light_icon(void *type_data)
{
	UNUSED_PARAMETER(type_data);
	return icon_path("icons/source-light.svg");
}
#endif

static void sm_defaults(obs_data_t *settings)
{
	sm_props_defaults(settings);
	obs_data_set_default_int(settings, "buffer_ms", 150);
	obs_data_set_default_bool(settings, "adaptive_buffer", true);
	obs_data_set_default_int(settings, "max_buffer_ms", 2000);
	obs_data_set_default_int(settings, "catchup_pct", 5);
	obs_data_set_default_bool(settings, "keep_pitch", true);
	obs_data_set_default_int(settings, "jump_ms", 1000);
	obs_data_set_default_int(settings, "stall_timeout_s", 5);
	obs_data_set_default_int(settings, "clear_after_s", 0);
	obs_data_set_default_bool(settings, "hide_corrupt", false);
	obs_data_set_default_bool(settings, "hw_decode", false);
	obs_data_set_default_bool(settings, "close_when_inactive", false);
	obs_data_set_default_bool(settings, "disable_video", false);
	obs_data_set_default_bool(settings, "debug_logging", false);
}

/* Pasted URLs often carry a stray space or line break at either end. */
static char *trimmed_copy(const char *str)
{
	if (!str)
		return NULL;
	while (isspace((unsigned char)*str))
		str++;
	size_t n = strlen(str);
	while (n && isspace((unsigned char)str[n - 1]))
		n--;
	return n ? bstrdup_n(str, n) : NULL;
}

static bool str_changed(const char *a, const char *b)
{
	if (!a || !b)
		return a != b;
	return strcmp(a, b) != 0;
}

static bool should_run(struct smooth_media_source *s)
{
	return s->url && *s->url &&
	       (!s->close_when_inactive || obs_source_showing(s->source));
}

static void sm_update(void *data, obs_data_t *settings)
{
	struct smooth_media_source *s = data;

	struct sm_tuning t = {0};
	sm_props_tuning(settings, &t);
	t.keep_pitch = obs_data_get_bool(settings, "keep_pitch");
	t.stall_timeout_ms =
		(int)obs_data_get_int(settings, "stall_timeout_s") * 1000;
	t.clear_after_s = (int)obs_data_get_int(settings, "clear_after_s");
	t.hide_corrupt = obs_data_get_bool(settings, "hide_corrupt");
	t.disable_video = obs_data_get_bool(settings, "disable_video");
	t.debug = obs_data_get_bool(settings, "debug_logging");
	if (t.buffer_ms < 20)
		t.buffer_ms = 20;
	if (t.max_buffer_ms < t.buffer_ms)
		t.max_buffer_ms = t.buffer_ms;
	if (t.catchup_pct < 0)
		t.catchup_pct = 0;
	if (t.catchup_pct > 25)
		t.catchup_pct = 25;
	if (t.stall_timeout_ms < 1000)
		t.stall_timeout_ms = 1000;
	pthread_mutex_lock(&s->tuning_mx);
	s->tuning = t;
	pthread_mutex_unlock(&s->tuning_mx);

	char *new_url = trimmed_copy(obs_data_get_string(settings, "input"));
	char *new_fmt =
		trimmed_copy(obs_data_get_string(settings, "input_format"));
	char *new_opts =
		trimmed_copy(obs_data_get_string(settings, "ffmpeg_options"));
	bool new_hw = obs_data_get_bool(settings, "hw_decode");

	pthread_mutex_lock(&s->lifecycle_mx);
	bool changed = str_changed(s->url, new_url) ||
		       str_changed(s->input_format, new_fmt) ||
		       str_changed(s->ffmpeg_options, new_opts) ||
		       s->hw_decode != new_hw;
	if (changed)
		sm_engine_stop(s);
	bfree(s->url);
	bfree(s->input_format);
	bfree(s->ffmpeg_options);
	s->url = new_url;
	s->input_format = new_fmt;
	s->ffmpeg_options = new_opts;
	s->hw_decode = new_hw;
	s->close_when_inactive =
		obs_data_get_bool(settings, "close_when_inactive");

	bool run = should_run(s);
	if (run && !s->engine_running)
		sm_engine_start(s);
	else if (!run && s->engine_running)
		sm_engine_stop(s);
	bool blank = !s->url;
	pthread_mutex_unlock(&s->lifecycle_mx);

	if (blank)
		obs_source_output_video(s->source, NULL);
}

/* ------------------------------------------------------------ lifecycle */

static void *sm_create(obs_data_t *settings, obs_source_t *source)
{
	struct smooth_media_source *s = bzalloc(sizeof(*s));
	s->source = source;
	pthread_mutex_init(&s->lifecycle_mx, NULL);
	pthread_mutex_init(&s->tuning_mx, NULL);
	pthread_mutex_init(&s->data_mx, NULL);
	pthread_mutex_init(&s->ring_mx, NULL);
	pthread_mutex_init(&s->vq_mx, NULL);
	pthread_cond_init(&s->vq_cond, NULL);
	pthread_mutex_init(&s->fq_mx, NULL);
	pthread_mutex_init(&s->clock_mx, NULL);
	pthread_mutex_init(&s->stats_mx, NULL);
	pthread_mutex_init(&s->state_mx, NULL);
	unit_track_reset(&s->vtrack);
	jitter_reset(&s->js);
	s->state = OBS_MEDIA_STATE_NONE;

	/* Frames are handed to OBS one canvas frame before they are due, so
	 * OBS must show the newest one instead of scheduling by timestamp. */
	obs_source_set_async_unbuffered(source, true);
	obs_source_set_async_decoupled(source, false);

	sm_props_migrate(settings);
	sm_update(s, settings);
	return s;
}

static void sm_destroy(void *data)
{
	struct smooth_media_source *s = data;
	pthread_mutex_lock(&s->lifecycle_mx);
	sm_engine_stop(s);
	pthread_mutex_unlock(&s->lifecycle_mx);

	audio_ring_free(&s->ring);
	pthread_mutex_destroy(&s->state_mx);
	pthread_mutex_destroy(&s->stats_mx);
	pthread_mutex_destroy(&s->clock_mx);
	pthread_mutex_destroy(&s->fq_mx);
	pthread_cond_destroy(&s->vq_cond);
	pthread_mutex_destroy(&s->vq_mx);
	pthread_mutex_destroy(&s->ring_mx);
	pthread_mutex_destroy(&s->data_mx);
	pthread_mutex_destroy(&s->tuning_mx);
	pthread_mutex_destroy(&s->lifecycle_mx);
	bfree(s->url);
	bfree(s->input_format);
	bfree(s->ffmpeg_options);
	bfree(s);
}

static void sm_show(void *data)
{
	struct smooth_media_source *s = data;
	pthread_mutex_lock(&s->lifecycle_mx);
	if (s->close_when_inactive && !s->engine_running && s->url)
		sm_engine_start(s);
	pthread_mutex_unlock(&s->lifecycle_mx);
}

static void sm_hide(void *data)
{
	struct smooth_media_source *s = data;
	pthread_mutex_lock(&s->lifecycle_mx);
	bool stop = s->close_when_inactive && s->engine_running;
	if (stop)
		sm_engine_stop(s);
	pthread_mutex_unlock(&s->lifecycle_mx);
	if (stop)
		obs_source_output_video(s->source, NULL);
}

static void sm_tick(void *data, float seconds)
{
	UNUSED_PARAMETER(seconds);
	struct smooth_media_source *s = data;
	if (s->engine_running)
		sm_present(s);
	if (os_atomic_exchange_bool(&s->notify_started, false))
		obs_source_media_started(s->source);
}

static void sm_restart(void *data)
{
	struct smooth_media_source *s = data;
	pthread_mutex_lock(&s->lifecycle_mx);
	if (should_run(s))
		sm_engine_start(s);
	pthread_mutex_unlock(&s->lifecycle_mx);
}

static void sm_stop(void *data)
{
	struct smooth_media_source *s = data;
	pthread_mutex_lock(&s->lifecycle_mx);
	sm_engine_stop(s);
	pthread_mutex_unlock(&s->lifecycle_mx);
	obs_source_output_video(s->source, NULL);
}

static enum obs_media_state sm_get_state(void *data)
{
	return get_media_state(data);
}

/* --------------------------------------------------------------- status */

bool smooth_media_get_status_snapshot(struct smooth_media_source *s,
				      struct smooth_media_status *status)
{
	if (!s || !status)
		return false;
	memset(status, 0, sizeof(*status));
	pthread_mutex_lock(&s->lifecycle_mx);
	status->url = s->url ? bstrdup(s->url) : NULL;
	status->active = s->engine_running;
	pthread_mutex_unlock(&s->lifecycle_mx);
	status->state = get_media_state(s);
	pthread_mutex_lock(&s->stats_mx);
	status->st = s->st;
	pthread_mutex_unlock(&s->stats_mx);
	return true;
}

void smooth_media_status_free(struct smooth_media_status *status)
{
	if (!status)
		return;
	bfree(status->url);
	memset(status, 0, sizeof(*status));
}

struct obs_source_info smooth_media_source_info = {
	.id = "smooth_media_source",
	.type = OBS_SOURCE_TYPE_INPUT,
	.output_flags = OBS_SOURCE_ASYNC_VIDEO | OBS_SOURCE_AUDIO |
			OBS_SOURCE_DO_NOT_DUPLICATE |
			OBS_SOURCE_CONTROLLABLE_MEDIA,
	.get_name = sm_get_name,
	.create = sm_create,
	.destroy = sm_destroy,
	.get_defaults = sm_defaults,
	.get_properties = sm_properties,
	.update = sm_update,
	.show = sm_show,
	.hide = sm_hide,
	.video_tick = sm_tick,
	.media_restart = sm_restart,
	.media_stop = sm_stop,
	.media_get_state = sm_get_state,
#ifdef SM_CUSTOM_ICON
	.icon_type = OBS_ICON_TYPE_CUSTOM,
	.get_dark_icon = sm_dark_icon,
	.get_light_icon = sm_light_icon,
#else
	.icon_type = OBS_ICON_TYPE_MEDIA,
#endif
};

void smooth_media_register(void)
{
	size_t size = sizeof(smooth_media_source_info);
#ifdef SM_CUSTOM_ICON
	/* OBS before 32.2 refuses a source info longer than its own, which
	 * ends before the icon callbacks */
	if (obs_get_version() < MAKE_SEMANTIC_VERSION(32, 2, 0)) {
		smooth_media_source_info.icon_type = OBS_ICON_TYPE_MEDIA;
		size = offsetof(struct obs_source_info, get_dark_icon);
	}
#endif
	obs_register_source_s(&smooth_media_source_info, size);
}
