#include "sm-update.h"

#include <obs-module.h>
#include <util/dstr.h>
#include <util/platform.h>
#include <util/threading.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winhttp.h>
#include <shellapi.h>
#endif

#ifndef SMOOTH_MEDIA_VERSION
#define SMOOTH_MEDIA_VERSION "2.1.0"
#endif

#define START_DELAY_MS 15000
#define MAX_BODY       (1024 * 1024)

static pthread_mutex_t upd_mx;
static bool upd_ready;
static pthread_t upd_thread;
static bool upd_started;
static volatile bool upd_stop;
static char upd_version[32];
static char upd_url[256];
static bool upd_newer;

static void parse_version(const char *s, long v[3])
{
	if (*s == 'v' || *s == 'V')
		s++;
	for (int i = 0; i < 3; i++) {
		char *end;
		v[i] = strtol(s, &end, 10);
		if (end == s || *end != '.')
			break;
		s = end + 1;
	}
}

/* "v2.10.1" > "2.9.3"; missing parts count as 0 */
static int compare_versions(const char *a, const char *b)
{
	long va[3] = {0}, vb[3] = {0};
	parse_version(a, va);
	parse_version(b, vb);
	for (int i = 0; i < 3; i++) {
		if (va[i] != vb[i])
			return va[i] < vb[i] ? -1 : 1;
	}
	return 0;
}

static bool check_disabled(void)
{
#ifdef _WIN32
	return GetEnvironmentVariableA("SMOOTH_MEDIA_NO_UPDATE_CHECK", NULL,
				       0) > 0;
#else
	return getenv("SMOOTH_MEDIA_NO_UPDATE_CHECK") != NULL;
#endif
}

#ifdef _WIN32
static HINTERNET upd_request; /* closed by sm_update_check_stop to cancel */

static char *fetch_latest_release(void)
{
	wchar_t agent[64];
	swprintf(agent, sizeof(agent) / sizeof(agent[0]),
		 L"obs-smooth-media/%hs", SMOOTH_MEDIA_VERSION);

	HINTERNET ses = WinHttpOpen(agent, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
				    WINHTTP_NO_PROXY_NAME,
				    WINHTTP_NO_PROXY_BYPASS, 0);
	if (!ses)
		ses = WinHttpOpen(agent, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
				  WINHTTP_NO_PROXY_NAME,
				  WINHTTP_NO_PROXY_BYPASS, 0);
	if (!ses)
		return NULL;
	WinHttpSetTimeouts(ses, 5000, 5000, 5000, 10000);

	char *body = NULL;
	HINTERNET con = WinHttpConnect(ses, L"api.github.com",
				       INTERNET_DEFAULT_HTTPS_PORT, 0);
	HINTERNET req = NULL;
	if (con)
		req = WinHttpOpenRequest(
			con, L"GET",
			L"/repos/sniffingpickles/obs-smooth-media/releases/latest",
			NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
			WINHTTP_FLAG_SECURE);
	if (req) {
		pthread_mutex_lock(&upd_mx);
		bool stop = upd_stop;
		if (!stop)
			upd_request = req;
		pthread_mutex_unlock(&upd_mx);
		if (stop) {
			WinHttpCloseHandle(req);
			req = NULL;
		}
	}

	if (req &&
	    WinHttpSendRequest(req,
			       L"Accept: application/vnd.github+json\r\n",
			       (DWORD)-1L, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
	    WinHttpReceiveResponse(req, NULL)) {
		DWORD status = 0, len = sizeof(status);
		WinHttpQueryHeaders(req,
				    WINHTTP_QUERY_STATUS_CODE |
					    WINHTTP_QUERY_FLAG_NUMBER,
				    WINHTTP_HEADER_NAME_BY_INDEX, &status, &len,
				    WINHTTP_NO_HEADER_INDEX);
		struct dstr d = {0};
		bool ok = status == 200;
		while (ok) {
			char buf[8192];
			DWORD got = 0;
			if (!WinHttpReadData(req, buf, sizeof(buf), &got)) {
				ok = false;
				break;
			}
			if (!got)
				break;
			if (d.len + got > MAX_BODY) {
				ok = false;
				break;
			}
			dstr_ncat(&d, buf, got);
		}
		if (ok && d.len)
			body = d.array;
		else
			dstr_free(&d);
	}

	pthread_mutex_lock(&upd_mx);
	if (req && upd_request == req) {
		upd_request = NULL;
		WinHttpCloseHandle(req);
	}
	pthread_mutex_unlock(&upd_mx);
	if (con)
		WinHttpCloseHandle(con);
	WinHttpCloseHandle(ses);
	return body;
}
#else
static char *fetch_latest_release(void)
{
	return NULL;
}
#endif

static void *update_thread(void *unused)
{
	(void)unused;
	os_set_thread_name("smooth-media: update check");
	for (int waited = 0;
	     waited < START_DELAY_MS && !os_atomic_load_bool(&upd_stop);
	     waited += 100)
		os_sleep_ms(100);
	if (os_atomic_load_bool(&upd_stop))
		return NULL;

	char *json = fetch_latest_release();
	if (!json)
		return NULL;
	obs_data_t *d = obs_data_create_from_json(json);
	bfree(json);
	if (!d)
		return NULL;
	const char *tag = obs_data_get_string(d, "tag_name");
	const char *page = obs_data_get_string(d, "html_url");
	if (tag && (*tag == 'v' || *tag == 'V'))
		tag++;
	/* the tag ends up in rich text: plain version characters only */
	bool plain = tag && *tag && strlen(tag) < sizeof(upd_version);
	for (const char *c = tag; plain && *c; c++)
		plain = (*c >= '0' && *c <= '9') || (*c >= 'a' && *c <= 'z') ||
			(*c >= 'A' && *c <= 'Z') || *c == '.' || *c == '-';
	if (plain && compare_versions(tag, SMOOTH_MEDIA_VERSION) > 0) {
		pthread_mutex_lock(&upd_mx);
		snprintf(upd_version, sizeof(upd_version), "%s", tag);
		/* only ever link to the project's own release pages */
		snprintf(upd_url, sizeof(upd_url), "%s",
			 page && !strncmp(page, SM_REPO_URL "/",
					  strlen(SM_REPO_URL "/"))
				 ? page
				 : SM_RELEASES_URL);
		upd_newer = true;
		pthread_mutex_unlock(&upd_mx);
		blog(LOG_INFO,
		     "[obs-smooth-media] Smooth Media Source %s is available "
		     "(this is %s)",
		     upd_version, SMOOTH_MEDIA_VERSION);
	}
	obs_data_release(d);
	return NULL;
}

void sm_update_check_start(void)
{
	if (!upd_ready) {
		pthread_mutex_init(&upd_mx, NULL);
		upd_ready = true;
	}
	if (upd_started || check_disabled())
		return;
	os_atomic_set_bool(&upd_stop, false);
	upd_started = pthread_create(&upd_thread, NULL, update_thread, NULL) ==
		      0;
}

void sm_update_check_stop(void)
{
	if (!upd_started)
		return;
	pthread_mutex_lock(&upd_mx);
	os_atomic_set_bool(&upd_stop, true);
#ifdef _WIN32
	/* cancels a request in flight instead of waiting for its timeout */
	if (upd_request) {
		WinHttpCloseHandle(upd_request);
		upd_request = NULL;
	}
#endif
	pthread_mutex_unlock(&upd_mx);
	pthread_join(upd_thread, NULL);
	upd_started = false;
}

bool sm_update_available(char *version, size_t version_size, char *url,
			 size_t url_size)
{
	if (!upd_ready)
		return false;
	pthread_mutex_lock(&upd_mx);
	bool newer = upd_newer;
	if (newer) {
		snprintf(version, version_size, "%s", upd_version);
		snprintf(url, url_size, "%s", upd_url);
	}
	pthread_mutex_unlock(&upd_mx);
	return newer;
}

void sm_open_url(const char *url)
{
	if (!url || (strncmp(url, "https://github.com/", 19) != 0 &&
		     strncmp(url, "https://IRLhosting.com", 22) != 0))
		return;
#ifdef _WIN32
	wchar_t *w = NULL;
	if (os_utf8_to_wcs_ptr(url, 0, &w) && w) {
		ShellExecuteW(NULL, L"open", w, NULL, NULL, SW_SHOWNORMAL);
		bfree(w);
	}
#endif
}

bool sm_update_launch(bool force)
{
#ifdef _WIN32
	char *script = obs_module_file("update.ps1");
	char *abs = script ? os_get_abs_path_ptr(script) : NULL;
	bfree(script);
	if (!abs) {
		sm_open_url(SM_RELEASES_URL);
		return true;
	}

	wchar_t sysdir[MAX_PATH];
	UINT n = GetSystemDirectoryW(sysdir, MAX_PATH);
	if (!n || n >= MAX_PATH) {
		bfree(abs);
		return false;
	}
	wchar_t ps[MAX_PATH + 64];
	swprintf(ps, sizeof(ps) / sizeof(ps[0]),
		 L"%ls\\WindowsPowerShell\\v1.0\\powershell.exe", sysdir);

	struct dstr args = {0};
	dstr_printf(&args,
		    "-NoLogo -NoProfile -ExecutionPolicy Bypass "
		    "-WindowStyle Hidden -File \"%s\" -RunningVersion %s%s",
		    abs, SMOOTH_MEDIA_VERSION, force ? " -Force" : "");
	bfree(abs);
	wchar_t *wargs = NULL;
	bool ok = false;
	if (os_utf8_to_wcs_ptr(args.array, args.len, &wargs) && wargs) {
		HINSTANCE r = ShellExecuteW(NULL, L"open", ps, wargs, NULL,
					    SW_HIDE);
		ok = (INT_PTR)r > 32;
		bfree(wargs);
	}
	dstr_free(&args);
	if (!ok)
		sm_open_url(SM_RELEASES_URL);
	return ok;
#else
	(void)force;
	return false;
#endif
}
