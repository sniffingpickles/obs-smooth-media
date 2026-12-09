#include <obs-module.h>
#include <util/dstr.h>
#include <string.h>
#include "smooth-media-source.h"
#include "sm-update.h"
#include "websocket-api.h"

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("obs-smooth-media", "en-US")
OBS_MODULE_AUTHOR("IRLhosting")

MODULE_EXPORT const char *obs_module_name(void)
{
	return "Smooth Media Source";
}

MODULE_EXPORT const char *obs_module_description(void)
{
	return "SRT/RTMP/RIST live input for IRL streams: jitter-adaptive "
	       "latency, lip-sync locked playout, and fast recovery from "
	       "drops, stalls and timestamp jumps";
}

static bool network_ready = false;

static void log_protocols(void)
{
	struct dstr list = {0};
	void *opaque = NULL;
	const char *name;
	bool have_rist = false, have_srt = false, have_rtmp = false;

	while ((name = avio_enum_protocols(&opaque, 0)) != NULL) {
		if (list.len)
			dstr_cat(&list, ", ");
		dstr_cat(&list, name);
		if (strcmp(name, "rist") == 0)
			have_rist = true;
		else if (strcmp(name, "srt") == 0)
			have_srt = true;
		else if (strcmp(name, "rtmp") == 0)
			have_rtmp = true;
	}

	blog(LOG_INFO, "[obs-smooth-media] FFmpeg input protocols: %s",
	     list.array ? list.array : "(none)");
	blog(LOG_INFO,
	     "[obs-smooth-media] protocol support: RTMP:%s SRT:%s RIST:%s",
	     have_rtmp ? "yes" : "NO", have_srt ? "yes" : "NO",
	     have_rist ? "yes" : "NO (librist not in this OBS's FFmpeg)");
	dstr_free(&list);
}

bool obs_module_load(void)
{
	network_ready = avformat_network_init() >= 0;
	smooth_media_register();
	blog(LOG_INFO, "[obs-smooth-media] Plugin loaded (v%s)",
	     SMOOTH_MEDIA_VERSION);
	log_protocols();
	return true;
}

void obs_module_post_load(void)
{
	smooth_media_websocket_init();
	sm_update_check_start();
}

void obs_module_unload(void)
{
	sm_update_check_stop();
	if (network_ready)
		avformat_network_deinit();
	network_ready = false;
	blog(LOG_INFO, "[obs-smooth-media] Plugin unloaded");
}
