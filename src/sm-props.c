/*
 * The properties page: a header, a live status card, latency profiles, a
 * check of the stream URL while it is typed, and notices for updates and
 * misplaced installs. Everything here runs on the UI thread.
 */
#include "sm-internal.h"
#include "sm-props.h"
#include "sm-update.h"

#include <util/dstr.h>
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define T(key) obs_module_text(key)

/* colors that read on both the dark and the light OBS themes */
#define C_GOOD  "#2fb565"
#define C_WARN  "#e0961f"
#define C_BAD   "#e0524a"
#define C_IDLE  "#8a8f99"
#define C_DIM   "#8a8f99"
#define C_TRACK "#5d626c"

/* ------------------------------------------------------------ profiles */

struct sm_profile {
	const char *id;
	const char *name; /* locale keys */
	const char *desc;
	int buffer_ms;
	int max_buffer_ms;
	int catchup_pct;
	int jump_ms;
};

static const struct sm_profile profiles[] = {
	{"low", "Profile.Low", "Profile.Low.Desc", 80, 1000, 8, 500},
	{"balanced", "Profile.Balanced", "Profile.Balanced.Desc", 150, 2000, 5,
	 1000},
	{"steady", "Profile.Steady", "Profile.Steady.Desc", 500, 5000, 5,
	 2000},
};
#define N_PROFILES (sizeof(profiles) / sizeof(profiles[0]))

static const char *tuning_keys[] = {"buffer_ms", "adaptive_buffer",
				    "max_buffer_ms", "catchup_pct",
				    "jump_ms"};

static const struct sm_profile *find_profile(const char *id)
{
	for (size_t i = 0; id && i < N_PROFILES; i++) {
		if (!strcmp(profiles[i].id, id))
			return &profiles[i];
	}
	return NULL;
}

static bool has_custom_tuning(obs_data_t *settings)
{
	for (size_t i = 0; i < sizeof(tuning_keys) / sizeof(tuning_keys[0]);
	     i++) {
		if (obs_data_has_user_value(settings, tuning_keys[i]))
			return true;
	}
	return false;
}

/* NULL means custom. Sources saved before profiles existed, and scripts
 * that set the values without a profile, keep their own values. */
static const struct sm_profile *resolve_profile(obs_data_t *settings)
{
	if (!obs_data_has_user_value(settings, "profile") &&
	    has_custom_tuning(settings))
		return NULL;
	return find_profile(obs_data_get_string(settings, "profile"));
}

void sm_props_defaults(obs_data_t *settings)
{
	obs_data_set_default_string(settings, "profile", "balanced");
	obs_data_set_default_bool(settings, "show_advanced", false);
}

void sm_props_migrate(obs_data_t *settings)
{
	if (!obs_data_has_user_value(settings, "profile") &&
	    has_custom_tuning(settings))
		obs_data_set_string(settings, "profile", "custom");
}

void sm_props_tuning(obs_data_t *settings, struct sm_tuning *t)
{
	const struct sm_profile *p = resolve_profile(settings);
	if (p) {
		t->buffer_ms = p->buffer_ms;
		t->adaptive = true;
		t->max_buffer_ms = p->max_buffer_ms;
		t->catchup_pct = p->catchup_pct;
		t->jump_ms = p->jump_ms;
	} else {
		t->buffer_ms = (int)obs_data_get_int(settings, "buffer_ms");
		t->adaptive = obs_data_get_bool(settings, "adaptive_buffer");
		t->max_buffer_ms =
			(int)obs_data_get_int(settings, "max_buffer_ms");
		t->catchup_pct = (int)obs_data_get_int(settings, "catchup_pct");
		t->jump_ms = (int)obs_data_get_int(settings, "jump_ms");
	}
}

/* ------------------------------------------------------------- helpers */

static obs_properties_t *root_of(obs_properties_t *props)
{
	obs_properties_t *parent;
	while ((parent = obs_properties_get_parent(props)) != NULL)
		props = parent;
	return props;
}

static void set_visible(obs_properties_t *root, const char *name, bool on)
{
	obs_property_t *p = obs_properties_get(root, name);
	if (p)
		obs_property_set_visible(p, on);
}

static void set_enabled(obs_properties_t *root, const char *name, bool on)
{
	obs_property_t *p = obs_properties_get(root, name);
	if (p)
		obs_property_set_enabled(p, on);
}

/* Escapes text for Qt rich text. */
static void cat_html(struct dstr *d, const char *text)
{
	for (const char *c = text; c && *c; c++) {
		switch (*c) {
		case '&': dstr_cat(d, "&amp;"); break;
		case '<': dstr_cat(d, "&lt;"); break;
		case '>': dstr_cat(d, "&gt;"); break;
		case '"': dstr_cat(d, "&quot;"); break;
		case '\'': dstr_cat(d, "&#39;"); break;
		default: dstr_cat_ch(d, *c);
		}
	}
}

/* file:/// URL of a data file, for <img> in rich text */
static bool cat_data_file_url(struct dstr *d, const char *file)
{
	char *rel = obs_module_file(file);
	char *abs = rel ? os_get_abs_path_ptr(rel) : NULL;
	bfree(rel);
	if (!abs)
		return false;
	dstr_cat(d, "file:///");
	for (const char *c = abs; *c; c++) {
		unsigned char ch = (unsigned char)*c;
		if (ch == '\\')
			dstr_cat_ch(d, '/');
		else if (ch == ' ' || ch == '%' || ch == '#' || ch == '\'' ||
			 ch == '"' || ch == '<' || ch == '>' || ch == '&' ||
			 ch < 0x20)
			dstr_catf(d, "%%%02X", ch);
		else
			dstr_cat_ch(d, (char)ch);
	}
	bfree(abs);
	return true;
}

static void cat_duration(struct dstr *d, int64_t ns)
{
	int64_t s = ns / 1000000000;
	if (s < 60)
		dstr_catf(d, "%lld s", (long long)s);
	else if (s < 3600)
		dstr_catf(d, "%lld:%02lld", (long long)(s / 60),
			  (long long)(s % 60));
	else
		dstr_catf(d, "%lld:%02lld:%02lld", (long long)(s / 3600),
			  (long long)(s / 60 % 60), (long long)(s % 60));
}

static void cat_ms(struct dstr *d, int64_t ns)
{
	int64_t ms = ns / 1000000;
	if (ms < 10000)
		dstr_catf(d, "%lld ms", (long long)ms);
	else
		dstr_catf(d, "%.1f s", (double)ms / 1000.0);
}

/* The nearest common frame rate within 2 %. FLV only estimates the rate from
 * the first timestamps, so a 30 fps RTMP feed can declare 30.30. */
static double snap_fps(double fps)
{
	static const double common[] = {23.976, 24.0,  25.0,   29.97, 30.0,
					 48.0,   50.0,  59.94,  60.0,  90.0,
					 100.0,  119.88, 120.0, 144.0, 240.0};
	double best = fps;
	double best_err = 0.02;

	for (size_t i = 0; i < sizeof(common) / sizeof(common[0]); i++) {
		double err = fabs(fps - common[i]) / common[i];
		if (err < best_err) {
			best_err = err;
			best = common[i];
		}
	}
	return best;
}

static const char *codec_label(const char *name)
{
	if (!name || !*name)
		return NULL;
	if (strstr(name, "h264"))
		return "H.264";
	if (strstr(name, "hevc") || strstr(name, "h265"))
		return "HEVC";
	if (strstr(name, "av1") || strstr(name, "dav1d"))
		return "AV1";
	if (strstr(name, "vp9"))
		return "VP9";
	if (strstr(name, "vp8"))
		return "VP8";
	if (strstr(name, "aac"))
		return "AAC";
	if (strstr(name, "opus"))
		return "Opus";
	if (strstr(name, "mp3"))
		return "MP3";
	if (strstr(name, "ac3"))
		return "AC-3";
	if (strstr(name, "pcm"))
		return "PCM";
	return name;
}

static void cat_bitrate(struct dstr *d, double kbps)
{
	if (kbps < 1000.0)
		dstr_catf(d, "%.0f kb/s", kbps);
	else
		dstr_catf(d, "%.1f Mb/s", kbps / 1000.0);
}

/* an icon from data/icons, inline in a line of rich text */
static void cat_icon(struct dstr *d, const char *name, int size)
{
	struct dstr file = {0}, url = {0};
	dstr_printf(&file, "icons/%s.svg", name);
	if (cat_data_file_url(&url, file.array))
		dstr_catf(d,
			  "<img src='%s' width='%d' height='%d' "
			  "style='vertical-align: middle'>&nbsp;&nbsp;",
			  url.array, size, size);
	dstr_free(&file);
	dstr_free(&url);
}

/* an icon in front of rich text. Inline: a table would lay out better, but
 * word-wrapped labels give tables a lot of extra height. */
static void cat_icon_row(struct dstr *d, const char *name, int size,
			 const char *html)
{
	cat_icon(d, name, size);
	dstr_cat(d, html ? html : "");
}

/* state: good, warn, bad or idle */
static void cat_dot(struct dstr *d, const char *state)
{
	char name[32];
	snprintf(name, sizeof(name), "status-%s", state);
	cat_icon(d, name, 14);
}

/* ---------------------------------------------------------------- header */

static void build_header(struct dstr *d)
{
	dstr_copy(d, "<table cellspacing='0' cellpadding='0'><tr>");
	struct dstr url = {0};
	if (cat_data_file_url(&url, "icons/logo.svg"))
		dstr_catf(d,
			  "<td valign='middle'><img src='%s' width='40' "
			  "height='40'></td><td width='12'></td>",
			  url.array);
	dstr_free(&url);
	dstr_catf(d,
		  "<td valign='middle'><span style='font-size:14pt; "
		  "font-weight:600'>Smooth Media Source</span>"
		  "&nbsp;&nbsp;<span style='color:" C_DIM "'>v%s</span><br>"
		  "<span style='color:" C_DIM "'>",
		  SMOOTH_MEDIA_VERSION);
	cat_html(d, T("Header.Tagline"));
	dstr_cat(d, "</span><br><a href='" SM_GUIDE_URL "'>");
	cat_html(d, T("Header.Guide"));
	dstr_cat(d, "</a>&nbsp;&nbsp;&middot;&nbsp;&nbsp;<a href='" SM_ISSUES_URL
		    "'>");
	cat_html(d, T("Header.Report"));
	dstr_cat(d, "</a>&nbsp;&nbsp;&middot;&nbsp;&nbsp;"
		    "<a href='https://IRLhosting.com'>IRLhosting</a>"
		    "</td></tr></table>");
}

/* ---------------------------------------------------------------- status */

static void cat_latency_bar(struct dstr *d, int64_t latency, int64_t max,
			    const char *color)
{
	const int cells = 24;
	int fill = max > 0 ? (int)((latency * cells + max / 2) / max) : 0;
	if (fill < 1 && latency > 0)
		fill = 1;
	if (fill > cells)
		fill = cells;
	dstr_catf(d, "<span style='color:%s'>", color);
	for (int i = 0; i < fill; i++)
		dstr_cat(d, "&#9473;");
	dstr_cat(d, "</span><span style='color:" C_TRACK "'>");
	for (int i = fill; i < cells; i++)
		dstr_cat(d, "&#9473;");
	dstr_cat(d, "</span>");
}

static void build_status(struct smooth_media_source *s, struct dstr *d)
{
	struct smooth_media_status status;
	dstr_free(d);
	if (!smooth_media_get_status_snapshot(s, &status))
		return;
	const struct sm_stats *st = &status.st;
	struct sm_tuning t;
	sm_get_tuning(s, &t);
	int64_t now = sm_now();
	bool has_url = status.url && *status.url;

	pthread_mutex_lock(&s->lifecycle_mx);
	bool sleeping = s->close_when_inactive && !s->engine_running;
	bool hw_wanted = s->hw_decode;
	pthread_mutex_unlock(&s->lifecycle_mx);

	/* headline */
	dstr_cat(d, "<p style='margin:0'><span style='font-size:12pt; "
		    "font-weight:600'>");
	const char *detail = NULL;
	struct dstr extra = {0};
	if (!has_url) {
		cat_dot(d, "idle");
		cat_html(d, T("Status.NoUrl"));
	} else if (!status.active) {
		cat_dot(d, "idle");
		cat_html(d, sleeping ? T("Status.Sleeping")
				     : T("Status.Stopped"));
	} else if (!st->connected) {
		if (st->open_failures > 0 && !st->connects) {
			cat_dot(d, "bad");
			cat_html(d, T("Status.CantReach"));
			dstr_catf(&extra, T("Status.Tries"),
				  st->open_failures);
			detail = T("Status.CantReach.Hint");
		} else if (st->connects) {
			cat_dot(d, "warn");
			cat_html(d, T("Status.Reconnecting"));
			if (st->open_failures > 0)
				dstr_catf(&extra, T("Status.Tries"),
					  st->open_failures);
		} else {
			cat_dot(d, "warn");
			cat_html(d, T("Status.Connecting"));
		}
	} else if (st->play == SM_PLAYING) {
		cat_dot(d, "good");
		cat_html(d, T("Status.Live"));
		dstr_cat(d, "</span><span style='font-size:12pt'>");
		const char *mood;
		if (st->speed > 1.002)
			mood = T("Status.Live.CatchingUp");
		else if (st->speed > 0.0 && st->speed < 0.998)
			mood = T("Status.Live.Building");
		else if (st->target_ns > SM_MS(t.buffer_ms) + SM_MS(100))
			mood = T("Status.Live.Rough");
		else
			mood = T("Status.Live.Smooth");
		dstr_cat(d, " &mdash; ");
		cat_html(d, mood);
	} else if (st->play == SM_STALLED) {
		cat_dot(d, "warn");
		cat_html(d, T("Status.Waiting"));
	} else {
		cat_dot(d, "warn");
		cat_html(d, T("Status.Starting"));
	}
	dstr_cat(d, "</span></p>");

	if (extra.len || (st->last_error[0] && !st->connected)) {
		dstr_cat(d, "<p style='margin:2px 0 0 0; color:" C_DIM "'>");
		if (extra.len)
			cat_html(d, extra.array);
		if (st->last_error[0] && !st->connected) {
			if (extra.len)
				dstr_cat(d, " &middot; ");
			cat_html(d, T("Status.LastError"));
			dstr_cat(d, " ");
			cat_html(d, st->last_error);
		}
		dstr_cat(d, "</p>");
	}
	if (detail) {
		dstr_cat(d, "<p style='margin:2px 0 0 0'>");
		cat_html(d, detail);
		dstr_cat(d, "</p>");
	}
	dstr_free(&extra);

	if (!status.active || !st->connects) {
		smooth_media_status_free(&status);
		return;
	}

	/* the feed */
	dstr_cat(d, "<p style='margin:8px 0 0 0'>");
	const char *vc = codec_label(st->vcodec);
	if (vc) {
		dstr_cat(d, "<b>");
		cat_html(d, vc);
		dstr_cat(d, "</b>");
		if (st->width > 0)
			dstr_catf(d, " %d&times;%d", st->width, st->height);
		/* the declared rate: the measured one wobbles with network
		 * bursts (30 fps arriving at 30.6 fps reads as "31 fps") */
		double fps = snap_fps(st->fps_stream > 0.5 ? st->fps_stream
							   : st->fps_in);
		if (fps > 0.5) {
			if (fabs(fps - round(fps)) < 0.01)
				dstr_catf(d, " &middot; %.0f fps", fps);
			else
				dstr_catf(d, " &middot; %.2f fps", fps);
		}
		dstr_cat(d, " &middot; ");
		cat_html(d, st->hw_active ? T("Status.Gpu")
			     : hw_wanted  ? T("Status.CpuFallback")
					  : T("Status.Cpu"));
	} else if (st->unreadable_track) {
		dstr_cat(d, "<span style='color:" C_BAD "'>");
		cat_html(d, T("Status.UnreadableVideo"));
		dstr_cat(d, "</span>");
	} else if (st->connected) {
		cat_html(d, T("Status.NoVideo"));
	}
	const char *ac = codec_label(st->acodec);
	if (ac) {
		dstr_cat(d, "<br><b>");
		cat_html(d, ac);
		dstr_cat(d, "</b>");
		if (st->in_sample_rate)
			dstr_catf(d, " %.1f kHz",
				  (double)st->in_sample_rate / 1000.0);
		if (st->in_channels == 1)
			dstr_catf(d, " %s", T("Status.Mono"));
		else if (st->in_channels == 2)
			dstr_catf(d, " %s", T("Status.Stereo"));
		else if (st->in_channels > 0)
			dstr_catf(d, " %d ch", st->in_channels);
	}
	if (st->kbps_in > 0.0) {
		dstr_cat(d, " &middot; ");
		cat_bitrate(d, st->kbps_in);
	}
	dstr_cat(d, "</p>");

	/* delay */
	if (st->play != SM_IDLE) {
		int64_t lat = st->latency_ns > 0 ? st->latency_ns : 0;
		int64_t max = SM_MS(t.adaptive ? t.max_buffer_ms : t.buffer_ms);
		if (max < SM_MS(500))
			max = SM_MS(500);
		bool behind = lat > st->target_ns + SM_MS(150);
		dstr_cat(d, "<p style='margin:8px 0 0 0'>");
		cat_html(d, T("Status.Delay"));
		dstr_cat(d, " <b>");
		cat_ms(d, lat);
		dstr_cat(d, "</b>&nbsp;&nbsp;");
		cat_latency_bar(d, lat, max, behind ? C_WARN : C_GOOD);
		dstr_cat(d, "<br><span style='color:" C_DIM "'>");
		cat_html(d, T("Status.Aim"));
		dstr_cat(d, " ");
		cat_ms(d, st->target_ns);
		dstr_cat(d, " &middot; ");
		cat_html(d, T("Status.Jitter"));
		dstr_cat(d, " ");
		cat_ms(d, st->jitter_ns);
		if (st->spike_ns > 0) {
			dstr_cat(d, " &middot; ");
			cat_html(d, T("Status.Spikes"));
			dstr_cat(d, " ");
			cat_ms(d, st->spike_ns);
		}
		if (st->speed > 1.002 || (st->speed > 0.0 && st->speed < 0.998))
			dstr_catf(d, " &middot; %s %.0f%%", T("Status.Speed"),
				  st->speed * 100.0);
		dstr_cat(d, "</span></p>");
	}

	/* the session so far */
	dstr_cat(d, "<p style='margin:8px 0 0 0; color:" C_DIM "'>");
	if (st->connected && st->connected_since_ns) {
		cat_html(d, T("Status.Connected"));
		dstr_cat(d, " ");
		cat_duration(d, now - st->connected_since_ns);
	} else {
		cat_html(d, T("Status.NotConnected"));
	}
	uint64_t reconnects = st->connects > 0 ? st->connects - 1 : 0;
	dstr_cat(d, " &middot; ");
	dstr_catf(d, T(reconnects == 1 ? "Status.Reconnect1"
				       : "Status.ReconnectN"),
		  (unsigned long long)reconnects);
	dstr_cat(d, " &middot; ");
	dstr_catf(d, T(st->stalls == 1 ? "Status.Freeze1" : "Status.FreezeN"),
		  (unsigned long long)st->stalls);
	if (st->stalls) {
		dstr_cat(d, " (");
		cat_ms(d, st->stall_ns_total);
		dstr_cat(d, ")");
	}
	dstr_cat(d, " &middot; ");
	dstr_catf(d, T(st->jumps == 1 ? "Status.Skip1" : "Status.SkipN"),
		  (unsigned long long)st->jumps);
	dstr_cat(d, "</p>");

	smooth_media_status_free(&status);
}

static bool refresh_clicked(obs_properties_t *props, obs_property_t *p,
			    void *data)
{
	UNUSED_PARAMETER(p);
	struct smooth_media_source *s = data;
	obs_property_t *card = obs_properties_get(root_of(props), "sm_status");
	if (!s || !card)
		return false;
	struct dstr html = {0};
	build_status(s, &html);
	obs_property_set_description(card, html.array ? html.array : "");
	dstr_free(&html);
	return true;
}

static bool reconnect_clicked(obs_properties_t *props, obs_property_t *p,
			      void *data)
{
	UNUSED_PARAMETER(p);
	struct smooth_media_source *s = data;
	if (!s)
		return false;
	obs_source_media_restart(s->source);
	obs_property_t *card = obs_properties_get(root_of(props), "sm_status");
	if (!card)
		return false;
	struct dstr html = {0};
	dstr_cat(&html, "<p style='margin:0'><span style='font-size:12pt; "
			"font-weight:600'>");
	cat_dot(&html, "warn");
	cat_html(&html, T("Status.Reconnecting"));
	dstr_cat(&html, "</span></p><p style='margin:2px 0 0 0; color:" C_DIM
			"'>");
	cat_html(&html, T("Status.RefreshHint"));
	dstr_cat(&html, "</p>");
	obs_property_set_description(card, html.array);
	dstr_free(&html);
	return true;
}

/* ------------------------------------------------------------ URL check */

static bool ffmpeg_has_protocol(const char *name)
{
	void *opaque = NULL;
	const char *p;
	while ((p = avio_enum_protocols(&opaque, 0)) != NULL) {
		if (!strcmp(p, name))
			return true;
	}
	return false;
}

/* Value of key in the query string, or NULL. */
static bool query_value(const char *url, const char *key, char *out,
			size_t size)
{
	const char *q = strchr(url, '?');
	size_t klen = strlen(key);
	while (q) {
		q++;
		if (!strncmp(q, key, klen) && q[klen] == '=') {
			const char *v = q + klen + 1;
			size_t n = strcspn(v, "&");
			if (n >= size)
				n = size - 1;
			memcpy(out, v, n);
			out[n] = 0;
			return true;
		}
		q = strchr(q, '&');
	}
	return false;
}

/* What the URL is, or what is wrong with it, without repeating any part
 * of it (it may hold keys). Only coarse facts, so the hint changes, and the
 * page redraws, rarely while the URL is typed. */
static enum obs_text_info_type describe_url(const char *url, struct dstr *d)
{
	dstr_free(d);
	while (url && isspace((unsigned char)*url))
		url++;
	if (!url || !*url) {
		dstr_copy(d, T("Hint.Empty"));
		return OBS_TEXT_INFO_NORMAL;
	}
	if (strpbrk(url, " \t")) {
		dstr_copy(d, T("Hint.Spaces"));
		return OBS_TEXT_INFO_WARNING;
	}
	const char *sep = strstr(url, "://");
	if (!sep) {
		bool path = (isalpha((unsigned char)url[0]) && url[1] == ':') ||
			    url[0] == '\\' || url[0] == '/';
		dstr_copy(d, T(path ? "Hint.File" : "Hint.NoScheme"));
		return OBS_TEXT_INFO_ERROR;
	}

	char scheme[16] = {0};
	size_t n = (size_t)(sep - url);
	if (n >= sizeof(scheme))
		n = sizeof(scheme) - 1;
	for (size_t i = 0; i < n; i++)
		scheme[i] = (char)tolower((unsigned char)url[i]);

	char v[128];
	if (!strcmp(scheme, "srt")) {
		if (!ffmpeg_has_protocol("srt")) {
			dstr_copy(d, T("Hint.NoProtocol"));
			return OBS_TEXT_INFO_ERROR;
		}
		if (query_value(url, "passphrase", v, sizeof(v)) &&
		    (strlen(v) < 10 || strlen(v) > 79)) {
			dstr_copy(d, T("Hint.SrtPassphrase"));
			return OBS_TEXT_INFO_WARNING;
		}
		if (query_value(url, "latency", v, sizeof(v)) && *v) {
			long long us = atoll(v);
			if (us > 0 && us < 20000) {
				dstr_printf(d, T("Hint.SrtLatency"), us,
					    us * 1000);
				return OBS_TEXT_INFO_WARNING;
			}
		}
		bool listener = query_value(url, "mode", v, sizeof(v)) &&
				!strcmp(v, "listener");
		dstr_copy(d, T(listener ? "Hint.SrtListener" : "Hint.Srt"));
		if (query_value(url, "streamid", v, sizeof(v)) && *v) {
			dstr_cat(d, " \xC2\xB7 ");
			dstr_cat(d, T("Hint.StreamId"));
		}
		if (query_value(url, "passphrase", v, sizeof(v)) && *v) {
			dstr_cat(d, " \xC2\xB7 ");
			dstr_cat(d, T("Hint.Encrypted"));
		}
		return OBS_TEXT_INFO_NORMAL;
	}
	if (!strcmp(scheme, "rtmp") || !strcmp(scheme, "rtmps")) {
		/* rtmp://host[:port]/app/key: the key is required to play */
		const char *path = strchr(sep + 3, '/');
		const char *key = path ? strchr(path + 1, '/') : NULL;
		if (!key || !key[1] || key[1] == '?') {
			dstr_copy(d, T("Hint.RtmpKey"));
			return OBS_TEXT_INFO_WARNING;
		}
		dstr_copy(d, T(scheme[4] ? "Hint.Rtmps" : "Hint.Rtmp"));
		return OBS_TEXT_INFO_NORMAL;
	}
	if (!strcmp(scheme, "rist")) {
		if (!ffmpeg_has_protocol("rist")) {
			dstr_copy(d, T("Hint.NoRist"));
			return OBS_TEXT_INFO_ERROR;
		}
		dstr_copy(d, T("Hint.Rist"));
		return OBS_TEXT_INFO_NORMAL;
	}
	if (!strcmp(scheme, "http") || !strcmp(scheme, "https")) {
		dstr_copy(d, T(strstr(url, ".m3u8") ? "Hint.Hls" : "Hint.Http"));
		return OBS_TEXT_INFO_WARNING;
	}
	if (!strcmp(scheme, "udp") || !strcmp(scheme, "rtp") ||
	    !strcmp(scheme, "tcp")) {
		dstr_copy(d, T("Hint.Udp"));
		return OBS_TEXT_INFO_NORMAL;
	}
	if (!ffmpeg_has_protocol(scheme)) {
		dstr_copy(d, T("Hint.NoProtocol"));
		return OBS_TEXT_INFO_ERROR;
	}
	dstr_copy(d, T("Hint.Other"));
	return OBS_TEXT_INFO_NORMAL;
}

static bool url_modified(obs_properties_t *props, obs_property_t *p,
			 obs_data_t *settings)
{
	UNUSED_PARAMETER(p);
	obs_property_t *hint = obs_properties_get(root_of(props), "url_hint");
	if (!hint)
		return false;
	const char *url = obs_data_get_string(settings, "input");
	struct dstr text = {0}, plain = {0}, html = {0};
	enum obs_text_info_type type = describe_url(url, &text);
	bool empty = true;
	for (const char *c = url; c && *c && empty; c++)
		empty = isspace((unsigned char)*c) != 0;
	const char *icon = type == OBS_TEXT_INFO_ERROR     ? "error"
			   : type == OBS_TEXT_INFO_WARNING ? "warning"
			   : empty                         ? "info"
							   : "ok";
	cat_html(&plain, text.array);
	cat_icon_row(&html, icon, 16, plain.array ? plain.array : "");
	const char *old = obs_property_description(hint);
	bool changed = obs_property_text_info_type(hint) != type || !old ||
		       strcmp(old, html.array ? html.array : "") != 0;
	if (changed) {
		obs_property_set_description(hint, html.array ? html.array
							      : "");
		obs_property_text_set_info_type(hint, type);
	}
	dstr_free(&text);
	dstr_free(&plain);
	dstr_free(&html);
	return changed;
}

/* ------------------------------------------------------------ callbacks */

static void write_int(obs_data_t *settings, const char *key, int v)
{
	if (obs_data_get_int(settings, key) != v)
		obs_data_set_int(settings, key, v);
}

static bool profile_modified(obs_properties_t *props, obs_property_t *p,
			     obs_data_t *settings)
{
	UNUSED_PARAMETER(p);
	obs_properties_t *root = root_of(props);
	const char *id = obs_data_get_string(settings, "profile");
	const struct sm_profile *pr = find_profile(id);
	if (pr) {
		/* so Custom starts from the profile last chosen */
		write_int(settings, "buffer_ms", pr->buffer_ms);
		write_int(settings, "max_buffer_ms", pr->max_buffer_ms);
		write_int(settings, "catchup_pct", pr->catchup_pct);
		write_int(settings, "jump_ms", pr->jump_ms);
		if (!obs_data_get_bool(settings, "adaptive_buffer"))
			obs_data_set_bool(settings, "adaptive_buffer", true);
	}
	bool custom = !pr;
	set_visible(root, "adaptive_buffer", custom);
	set_visible(root, "buffer_ms", custom);
	set_visible(root, "max_buffer_ms", custom);
	set_visible(root, "catchup_pct", custom);
	set_visible(root, "keep_pitch", custom);
	set_visible(root, "jump_ms", custom);
	obs_property_t *desc = obs_properties_get(root, "profile_desc");
	if (desc) {
		char icon[32];
		struct dstr text = {0}, html = {0};
		snprintf(icon, sizeof(icon), "profile-%s",
			 pr ? pr->id : "custom");
		cat_html(&text, T(pr ? pr->desc : "Profile.Custom.Desc"));
		cat_icon_row(&html, icon, 18, text.array ? text.array : "");
		obs_property_set_description(desc, html.array);
		dstr_free(&text);
		dstr_free(&html);
	}
	return true;
}

static bool adaptive_modified(obs_properties_t *props, obs_property_t *p,
			      obs_data_t *settings)
{
	UNUSED_PARAMETER(p);
	set_enabled(root_of(props), "max_buffer_ms",
		    obs_data_get_bool(settings, "adaptive_buffer"));
	return true;
}

static bool catchup_modified(obs_properties_t *props, obs_property_t *p,
			     obs_data_t *settings)
{
	UNUSED_PARAMETER(p);
	obs_property_t *pitch = obs_properties_get(root_of(props), "keep_pitch");
	bool on = obs_data_get_int(settings, "catchup_pct") > 0;
	if (!pitch || obs_property_enabled(pitch) == on)
		return false;
	obs_property_set_enabled(pitch, on);
	return true;
}

static bool video_modified(obs_properties_t *props, obs_property_t *p,
			   obs_data_t *settings)
{
	UNUSED_PARAMETER(p);
	obs_properties_t *root = root_of(props);
	bool on = !obs_data_get_bool(settings, "disable_video");
	set_enabled(root, "hw_decode", on);
	set_enabled(root, "hide_corrupt", on);
	set_enabled(root, "clear_after_s", on);
	return true;
}

static bool advanced_in_use(obs_data_t *settings)
{
	return *obs_data_get_string(settings, "input_format") ||
	       *obs_data_get_string(settings, "ffmpeg_options") ||
	       obs_data_get_bool(settings, "close_when_inactive") ||
	       obs_data_get_bool(settings, "debug_logging");
}

static bool advanced_modified(obs_properties_t *props, obs_property_t *p,
			      obs_data_t *settings)
{
	UNUSED_PARAMETER(p);
	set_visible(root_of(props), "grp_advanced",
		    obs_data_get_bool(settings, "show_advanced") ||
			    advanced_in_use(settings));
	return true;
}

static bool update_clicked(obs_properties_t *props, obs_property_t *p,
			   void *data)
{
	UNUSED_PARAMETER(props);
	UNUSED_PARAMETER(p);
	UNUSED_PARAMETER(data);
	sm_update_launch(false);
	return false;
}

static bool repair_clicked(obs_properties_t *props, obs_property_t *p,
			   void *data)
{
	UNUSED_PARAMETER(props);
	UNUSED_PARAMETER(p);
	UNUSED_PARAMETER(data);
	sm_update_launch(true);
	return false;
}

/* ------------------------------------------------------------- notices */

/* OBS 33 loads plugins from <plugins>/<name>/<name>.dll and flags the
 * older bin/64bit and obs-plugins/64bit folders as Legacy; OBS 34 stops
 * loading them. */
static bool in_legacy_folder(void)
{
	if (obs_get_version() < MAKE_SEMANTIC_VERSION(33, 0, 0))
		return false;
	const char *bin = obs_get_module_binary_path(obs_current_module());
	if (!bin)
		return false;
	const char *end = bin + strlen(bin);
	const char *last = NULL, *prev = NULL;
	for (const char *c = bin; c < end; c++) {
		if (*c == '/' || *c == '\\') {
			prev = last;
			last = c;
		}
	}
	if (!last || !prev)
		return false;
	return (size_t)(last - prev - 1) == 5 && !strncmp(prev + 1, "64bit", 5);
}

static void add_notices(obs_properties_t *props)
{
	char version[32], page[256];
	obs_property_t *p;
	struct dstr d = {0}, text = {0};

	if (sm_update_available(version, sizeof(version), page,
				sizeof(page))) {
		/* the version is plain [0-9A-Za-z.-]: see sm-update.c */
		dstr_printf(&text, T("Notice.Update"), version,
			    SMOOTH_MEDIA_VERSION);
		cat_icon_row(&d, "update", 18, text.array);
		p = obs_properties_add_text(props, "sm_update_notice", d.array,
					    OBS_TEXT_INFO);
		obs_property_text_set_info_word_wrap(p, true);
#ifdef _WIN32
		obs_properties_add_button2(props, "sm_update_now",
					   T("Notice.UpdateNow"),
					   update_clicked, NULL);
#endif
		p = obs_properties_add_button2(props, "sm_whats_new",
					       T("Notice.WhatsNew"), NULL, NULL);
		obs_property_button_set_type(p, OBS_BUTTON_URL);
		obs_property_button_set_url(p, page);
	}

	if (in_legacy_folder()) {
		dstr_free(&d);
		dstr_free(&text);
		cat_html(&text, T("Notice.Legacy"));
		cat_icon_row(&d, "warning", 18, text.array);
		p = obs_properties_add_text(props, "sm_legacy_notice", d.array,
					    OBS_TEXT_INFO);
		obs_property_text_set_info_type(p, OBS_TEXT_INFO_WARNING);
		obs_property_text_set_info_word_wrap(p, true);
#ifdef _WIN32
		obs_properties_add_button2(props, "sm_repair",
					   T("Notice.Repair"), repair_clicked,
					   NULL);
#endif
	}
	dstr_free(&d);
	dstr_free(&text);
}

/* ------------------------------------------------------------ the page */

obs_properties_t *sm_properties(void *data)
{
	struct smooth_media_source *s = data;
	obs_properties_t *props = obs_properties_create();
	obs_properties_set_flags(props, OBS_PROPERTIES_DEFER_UPDATE);
	obs_property_t *p;
	struct dstr html = {0};

	build_header(&html);
	p = obs_properties_add_text(props, "sm_header", html.array,
				    OBS_TEXT_INFO);
	obs_property_text_set_info_word_wrap(p, false);
	add_notices(props);

	if (s) {
		obs_properties_t *st = obs_properties_create();
		build_status(s, &html);
		p = obs_properties_add_text(st, "sm_status",
					    html.array ? html.array : "",
					    OBS_TEXT_INFO);
		obs_property_text_set_info_word_wrap(p, true);
		obs_properties_add_button2(st, "sm_refresh",
					   T("Status.Refresh"), refresh_clicked,
					   s);
		obs_properties_add_button2(st, "sm_reconnect",
					   T("Status.ReconnectNow"),
					   reconnect_clicked, s);
		obs_properties_add_group(props, "grp_status",
					 T("Group.Status"), OBS_GROUP_NORMAL,
					 st);
	}
	dstr_free(&html);

	obs_properties_t *conn = obs_properties_create();
	p = obs_properties_add_text(conn, "input", T("Url"), OBS_TEXT_DEFAULT);
	obs_property_set_long_description(p, T("Url.Tip"));
	obs_property_set_modified_callback(p, url_modified);
	p = obs_properties_add_text(conn, "url_hint", "", OBS_TEXT_INFO);
	obs_property_text_set_info_word_wrap(p, true);
	p = obs_properties_add_int_slider(conn, "stall_timeout_s",
					  T("StallTimeout"), 2, 30, 1);
	obs_property_int_set_suffix(p, " s");
	obs_property_set_long_description(p, T("StallTimeout.Tip"));
	obs_properties_add_group(props, "grp_connection", T("Group.Connection"),
				 OBS_GROUP_NORMAL, conn);

	obs_properties_t *lat = obs_properties_create();
	p = obs_properties_add_list(lat, "profile", T("Profile"),
				    OBS_COMBO_TYPE_RADIO,
				    OBS_COMBO_FORMAT_STRING);
	for (size_t i = 0; i < N_PROFILES; i++)
		obs_property_list_add_string(p, T(profiles[i].name),
					     profiles[i].id);
	obs_property_list_add_string(p, T("Profile.Custom"), "custom");
	obs_property_set_modified_callback(p, profile_modified);
	p = obs_properties_add_text(lat, "profile_desc", "", OBS_TEXT_INFO);
	obs_property_text_set_info_word_wrap(p, true);
	p = obs_properties_add_bool(lat, "adaptive_buffer", T("Adaptive"));
	obs_property_set_long_description(p, T("Adaptive.Tip"));
	obs_property_set_modified_callback(p, adaptive_modified);
	p = obs_properties_add_int_slider(lat, "buffer_ms", T("MinBuffer"), 40,
					  3000, 10);
	obs_property_int_set_suffix(p, " ms");
	obs_property_set_long_description(p, T("MinBuffer.Tip"));
	p = obs_properties_add_int_slider(lat, "max_buffer_ms", T("MaxBuffer"),
					  200, 10000, 50);
	obs_property_int_set_suffix(p, " ms");
	obs_property_set_long_description(p, T("MaxBuffer.Tip"));
	p = obs_properties_add_int_slider(lat, "catchup_pct", T("Catchup"), 0,
					  15, 1);
	obs_property_int_set_suffix(p, " %");
	obs_property_set_long_description(p, T("Catchup.Tip"));
	obs_property_set_modified_callback(p, catchup_modified);
	p = obs_properties_add_bool(lat, "keep_pitch", T("KeepPitch"));
	obs_property_set_long_description(p, T("KeepPitch.Tip"));
	p = obs_properties_add_int_slider(lat, "jump_ms", T("Jump"), 0, 10000,
					  50);
	obs_property_int_set_suffix(p, " ms");
	obs_property_set_long_description(p, T("Jump.Tip"));
	obs_properties_add_group(props, "grp_latency", T("Group.Latency"),
				 OBS_GROUP_NORMAL, lat);

	obs_properties_t *vid = obs_properties_create();
	p = obs_properties_add_bool(vid, "hw_decode", T("HwDecode"));
	obs_property_set_long_description(p, T("HwDecode.Tip"));
	p = obs_properties_add_bool(vid, "hide_corrupt", T("HideCorrupt"));
	obs_property_set_long_description(p, T("HideCorrupt.Tip"));
	p = obs_properties_add_int_slider(vid, "clear_after_s", T("ClearAfter"),
					  0, 120, 1);
	obs_property_int_set_suffix(p, " s");
	obs_property_set_long_description(p, T("ClearAfter.Tip"));
	p = obs_properties_add_bool(vid, "disable_video", T("DisableVideo"));
	obs_property_set_modified_callback(p, video_modified);
	obs_properties_add_group(props, "grp_video", T("Group.Video"),
				 OBS_GROUP_NORMAL, vid);

	obs_properties_t *adv = obs_properties_create();
	p = obs_properties_add_text(adv, "input_format", T("InputFormat"),
				    OBS_TEXT_DEFAULT);
	obs_property_set_long_description(p, T("InputFormat.Tip"));
	p = obs_properties_add_text(adv, "ffmpeg_options", T("FfmpegOptions"),
				    OBS_TEXT_DEFAULT);
	obs_property_set_long_description(p, T("FfmpegOptions.Tip"));
	p = obs_properties_add_bool(adv, "close_when_inactive",
				    T("CloseWhenInactive"));
	obs_property_set_long_description(p, T("CloseWhenInactive.Tip"));
	p = obs_properties_add_bool(adv, "debug_logging", T("DebugLogging"));
	obs_property_set_long_description(p, T("DebugLogging.Tip"));
	obs_properties_add_group(props, "grp_advanced", T("Group.Advanced"),
				 OBS_GROUP_NORMAL, adv);

	p = obs_properties_add_bool(props, "show_advanced", T("ShowAdvanced"));
	obs_property_set_modified_callback(p, advanced_modified);
	return props;
}
