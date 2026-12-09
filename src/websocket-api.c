#include "websocket-api.h"
#include "smooth-media-source.h"

#include <obs-module.h>
#include <util/dstr.h>
#include "obs-websocket-api.h"

static obs_websocket_vendor vendor = NULL;

/* Source lookup */

struct source_find_ctx {
	const char *name;
	obs_source_t *source;
};

static bool find_source_by_name(void *data, obs_source_t *source)
{
	struct source_find_ctx *ctx = data;
	const char *id = obs_source_get_unversioned_id(source);
	const char *name = obs_source_get_name(source);

	if (id && strcmp(id, "smooth_media_source") == 0 &&
	    name && strcmp(name, ctx->name) == 0) {
		ctx->source = obs_source_get_ref(source);
		return false; /* stop enumeration */
	}
	return true;
}

static obs_source_t *find_smooth_source(const char *name)
{
	if (!name || !*name)
		return NULL;

	struct source_find_ctx ctx = {name, NULL};
	obs_enum_sources(find_source_by_name, &ctx);
	return ctx.source;
}

/* SetStreamURL: { "sourceName": "...", "url": "rtmp://..." } */

static void on_set_stream_url(obs_data_t *request_data, obs_data_t *response_data, void *priv_data)
{
	UNUSED_PARAMETER(priv_data);

	const char *source_name = obs_data_get_string(request_data, "sourceName");
	const char *url = obs_data_get_string(request_data, "url");

	if (!source_name || !*source_name) {
		obs_data_set_bool(response_data, "success", false);
		obs_data_set_string(response_data, "error", "Missing 'sourceName' parameter");
		return;
	}

	if (!url || !*url) {
		obs_data_set_bool(response_data, "success", false);
		obs_data_set_string(response_data, "error", "Missing 'url' parameter");
		return;
	}

	obs_source_t *source = find_smooth_source(source_name);
	if (!source) {
		obs_data_set_bool(response_data, "success", false);
		obs_data_set_string(response_data, "error", "Source not found");
		return;
	}

	/* Update the source settings and trigger reconnect */
	obs_data_t *settings = obs_source_get_settings(source);
	obs_data_set_string(settings, "input", url);
	obs_source_update(source, settings);
	obs_data_release(settings);
	obs_source_release(source);

	/* Stream URLs commonly embed publish/playback credentials. Never copy
	 * them into the long-lived OBS log. */
	blog(LOG_INFO, "[obs-smooth-media] WebSocket: SetStreamURL '%s' updated",
	     source_name);

	obs_data_set_bool(response_data, "success", true);
	obs_data_set_string(response_data, "url", url);
}

/* GetStreamURL: { "sourceName": "..." } */

static void on_get_stream_url(obs_data_t *request_data, obs_data_t *response_data, void *priv_data)
{
	UNUSED_PARAMETER(priv_data);

	const char *source_name = obs_data_get_string(request_data, "sourceName");

	if (!source_name || !*source_name) {
		obs_data_set_bool(response_data, "success", false);
		obs_data_set_string(response_data, "error", "Missing 'sourceName' parameter");
		return;
	}

	obs_source_t *source = find_smooth_source(source_name);
	if (!source) {
		obs_data_set_bool(response_data, "success", false);
		obs_data_set_string(response_data, "error", "Source not found");
		return;
	}

	obs_data_t *settings = obs_source_get_settings(source);
	const char *url = obs_data_get_string(settings, "input");

	obs_data_set_bool(response_data, "success", true);
	obs_data_set_string(response_data, "url", url ? url : "");
	obs_data_release(settings);
	obs_source_release(source);
}

/* GetStatus: { "sourceName": "..." } */

static void on_get_status(obs_data_t *request_data, obs_data_t *response_data, void *priv_data)
{
	UNUSED_PARAMETER(priv_data);

	const char *source_name = obs_data_get_string(request_data, "sourceName");

	if (!source_name || !*source_name) {
		obs_data_set_bool(response_data, "success", false);
		obs_data_set_string(response_data, "error", "Missing 'sourceName' parameter");
		return;
	}

	obs_source_t *source = find_smooth_source(source_name);
	if (!source) {
		obs_data_set_bool(response_data, "success", false);
		obs_data_set_string(response_data, "error", "Source not found");
		return;
	}

	struct smooth_media_source *s = obs_obj_get_data(source);
	if (!s) {
		obs_data_set_bool(response_data, "success", false);
		obs_data_set_string(response_data, "error", "Source data unavailable");
		obs_source_release(source);
		return;
	}

	struct smooth_media_status status;
	if (!smooth_media_get_status_snapshot(s, &status)) {
		obs_data_set_bool(response_data, "success", false);
		obs_data_set_string(response_data, "error",
				    "Unable to snapshot source status");
		obs_source_release(source);
		return;
	}

	const char *state_str;
	switch (status.state) {
	case OBS_MEDIA_STATE_NONE:    state_str = "none"; break;
	case OBS_MEDIA_STATE_PLAYING: state_str = "playing"; break;
	case OBS_MEDIA_STATE_OPENING: state_str = "opening"; break;
	case OBS_MEDIA_STATE_BUFFERING: state_str = "buffering"; break;
	case OBS_MEDIA_STATE_PAUSED:  state_str = "paused"; break;
	case OBS_MEDIA_STATE_STOPPED: state_str = "stopped"; break;
	case OBS_MEDIA_STATE_ENDED:   state_str = "ended"; break;
	case OBS_MEDIA_STATE_ERROR:   state_str = "error"; break;
	default: state_str = "unknown"; break;
	}

	const struct sm_stats *st = &status.st;
	obs_data_set_bool(response_data, "success", true);
	obs_data_set_string(response_data, "state", state_str);
	obs_data_set_bool(response_data, "active", status.active);
	obs_data_set_bool(response_data, "connected", st->connected);
	obs_data_set_bool(response_data, "reconnecting",
			  status.active && !st->connected);
	obs_data_set_string(response_data, "url",
			    status.url ? status.url : "");
	obs_data_set_string(response_data, "playback",
			    st->play == SM_PLAYING   ? "playing"
			    : st->play == SM_STALLED ? "stalled"
						     : "idle");
	obs_data_set_int(response_data, "latencyMs", st->latency_ns / 1000000);
	obs_data_set_int(response_data, "targetMs", st->target_ns / 1000000);
	obs_data_set_int(response_data, "jitterMs", st->jitter_ns / 1000000);
	obs_data_set_int(response_data, "audioBufferMs",
			 st->abuf_ns < 0 ? -1 : st->abuf_ns / 1000000);
	obs_data_set_int(response_data, "videoBufferMs",
			 st->vbuf_ns < 0 ? -1 : st->vbuf_ns / 1000000);
	obs_data_set_double(response_data, "speed", st->speed);
	obs_data_set_int(response_data, "stalls", (long long)st->stalls);
	obs_data_set_int(response_data, "stallMsTotal",
			 st->stall_ns_total / 1000000);
	obs_data_set_int(response_data, "jumps", (long long)st->jumps);
	obs_data_set_int(response_data, "jumpMsTotal",
			 st->jump_ns_total / 1000000);
	obs_data_set_int(response_data, "holesSkipped",
			 (long long)st->holes_skipped);
	obs_data_set_int(response_data, "audioConcealedMs",
			 (long long)st->audio_concealed_ms);
	obs_data_set_int(response_data, "connects", (long long)st->connects);
	obs_data_set_int(response_data, "disconnects",
			 (long long)st->disconnects);
	obs_data_set_int(response_data, "epochs", (long long)st->epochs);
	obs_data_set_int(response_data, "streamSwitches",
			 (long long)st->stream_switches);
	obs_data_set_double(response_data, "inKbps", st->kbps_in);
	obs_data_set_double(response_data, "inFps", st->fps_in);
	obs_data_set_string(response_data, "videoCodec", st->vcodec);
	obs_data_set_string(response_data, "audioCodec", st->acodec);
	obs_data_set_int(response_data, "width", st->width);
	obs_data_set_int(response_data, "height", st->height);
	obs_data_set_bool(response_data, "hwDecode", st->hw_active);
	obs_data_set_int(response_data, "videoDecoded",
			 (long long)st->v_decoded);
	obs_data_set_int(response_data, "videoFramesOut",
			 (long long)st->v_presented);
	obs_data_set_int(response_data, "videoLateDropped",
			 (long long)st->v_late_dropped);
	obs_data_set_int(response_data, "videoCorruptHeld",
			 (long long)st->v_corrupt_held);
	obs_data_set_int(response_data, "videoDecodeErrors",
			 (long long)st->v_decode_errors);
	obs_data_set_double(response_data, "videoDecodeMs", st->v_decode_ms);
	obs_data_set_int(response_data, "videoPipelineFrames",
			 st->v_pipeline_frames);

	smooth_media_status_free(&status);
	obs_source_release(source);
}

/* RestartSource: { "sourceName": "..." } */

static void on_restart_source(obs_data_t *request_data, obs_data_t *response_data, void *priv_data)
{
	UNUSED_PARAMETER(priv_data);

	const char *source_name = obs_data_get_string(request_data, "sourceName");

	if (!source_name || !*source_name) {
		obs_data_set_bool(response_data, "success", false);
		obs_data_set_string(response_data, "error", "Missing 'sourceName' parameter");
		return;
	}

	obs_source_t *source = find_smooth_source(source_name);
	if (!source) {
		obs_data_set_bool(response_data, "success", false);
		obs_data_set_string(response_data, "error", "Source not found");
		return;
	}

	/* Queue the source's actual media_restart callback. Re-applying
	 * unchanged settings does not restart this source and made the old
	 * vendor request report success without doing anything. */
	obs_source_media_restart(source);
	obs_source_release(source);

	blog(LOG_INFO, "[obs-smooth-media] WebSocket: RestartSource '%s'",
	     source_name);

	obs_data_set_bool(response_data, "success", true);
}

/* ListSources: no parameters */

struct source_list_ctx {
	obs_data_array_t *array;
};

static bool list_source_cb(void *data, obs_source_t *source)
{
	struct source_list_ctx *ctx = data;
	const char *id = obs_source_get_unversioned_id(source);

	if (id && strcmp(id, "smooth_media_source") == 0) {
		obs_data_t *item = obs_data_create();
		obs_data_set_string(item, "name", obs_source_get_name(source));

		obs_data_t *settings = obs_source_get_settings(source);
		const char *url = obs_data_get_string(settings, "input");
		obs_data_set_string(item, "url", url ? url : "");
		obs_data_release(settings);

		obs_data_array_push_back(ctx->array, item);
		obs_data_release(item);
	}
	return true;
}

static void on_list_sources(obs_data_t *request_data, obs_data_t *response_data, void *priv_data)
{
	UNUSED_PARAMETER(request_data);
	UNUSED_PARAMETER(priv_data);

	obs_data_array_t *array = obs_data_array_create();
	struct source_list_ctx ctx = {array};
	obs_enum_sources(list_source_cb, &ctx);

	obs_data_set_bool(response_data, "success", true);
	obs_data_set_array(response_data, "sources", array);
	obs_data_array_release(array);
}

/* Public API */

void smooth_media_websocket_init(void)
{
	vendor = obs_websocket_register_vendor("obs-smooth-media");
	if (!vendor) {
		blog(LOG_WARNING, "[obs-smooth-media] WebSocket vendor registration failed "
		     "(obs-websocket may not be installed)");
		return;
	}

	bool ok = true;
	ok = obs_websocket_vendor_register_request(vendor, "SetStreamURL", on_set_stream_url, NULL) && ok;
	ok = obs_websocket_vendor_register_request(vendor, "GetStreamURL", on_get_stream_url, NULL) && ok;
	ok = obs_websocket_vendor_register_request(vendor, "GetStatus", on_get_status, NULL) && ok;
	ok = obs_websocket_vendor_register_request(vendor, "RestartSource", on_restart_source, NULL) && ok;
	ok = obs_websocket_vendor_register_request(vendor, "ListSources", on_list_sources, NULL) && ok;

	if (!ok)
		blog(LOG_WARNING, "[obs-smooth-media] Some WebSocket requests failed to register");

	blog(LOG_INFO, "[obs-smooth-media] WebSocket vendor API registered:");
	blog(LOG_INFO, "[obs-smooth-media]   - SetStreamURL");
	blog(LOG_INFO, "[obs-smooth-media]   - GetStreamURL");
	blog(LOG_INFO, "[obs-smooth-media]   - GetStatus");
	blog(LOG_INFO, "[obs-smooth-media]   - RestartSource");
	blog(LOG_INFO, "[obs-smooth-media]   - ListSources");
}
