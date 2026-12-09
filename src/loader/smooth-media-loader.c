/*
 * The module OBS loads on Windows. It links no FFmpeg. It checks which
 * FFmpeg libraries the running OBS ships, loads the plugin build made for
 * them from the plugin's data folder (bin/obs-smooth-media-ffmpegNN.dll)
 * and hands every module call on to it. One install therefore keeps
 * working when an OBS update moves to another FFmpeg.
 *
 * When no build fits, it registers a stand-in for the source type: scenes
 * keep their Smooth Media sources and settings, and the properties page
 * says what happened and offers the updater.
 */
#include <obs-module.h>
#include <util/dstr.h>
#include <util/platform.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>

OBS_DECLARE_MODULE()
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

/* FFmpeg builds shipped in data/bin, newest first */
static const int abis[] = {62, 61};

typedef void (*set_pointer_fn)(obs_module_t *);
typedef bool (*load_fn)(void);
typedef void (*void_fn)(void);
typedef void (*set_locale_fn)(const char *);
typedef bool (*get_string_fn)(const char *, const char **);

static HMODULE impl;
static set_pointer_fn impl_set_pointer;
static load_fn impl_load;
static void_fn impl_post_load;
static void_fn impl_unload;
static void_fn impl_free_locale;
static set_locale_fn impl_set_locale;
static get_string_fn impl_get_string;
static char *locale;
static char problem[512];

static bool next_to_obs(const wchar_t *file)
{
	wchar_t path[1024];
	DWORD n = GetModuleFileNameW(NULL, path, 1024);
	if (!n || n >= 1024)
		return false;
	wchar_t *slash = wcsrchr(path, L'\\');
	if (!slash)
		return false;
	size_t room = 1024 - (size_t)(slash + 1 - path);
	if (wcscpy_s(slash + 1, room, file) != 0)
		return false;
	return GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
}

static int detect_ffmpeg(void)
{
	for (size_t i = 0; i < sizeof(abis) / sizeof(abis[0]); i++) {
		wchar_t name[32];
		swprintf(name, 32, L"avformat-%d.dll", abis[i]);
		if (GetModuleHandleW(name) || next_to_obs(name))
			return abis[i];
	}
	return 0;
}

static FARPROC sym(const char *name)
{
	return GetProcAddress(impl, name);
}

static bool load_impl(void)
{
	int abi = detect_ffmpeg();
	if (!abi) {
		snprintf(problem, sizeof(problem),
			 "This version of OBS uses a newer FFmpeg than this "
			 "Smooth Media Source was built for.");
		return false;
	}

	char file[64];
	snprintf(file, sizeof(file), "bin/obs-smooth-media-ffmpeg%d.dll", abi);
	char *rel = obs_module_file(file);
	char *path = rel ? os_get_abs_path_ptr(rel) : NULL;
	bfree(rel);
	if (!path) {
		snprintf(problem, sizeof(problem),
			 "The plugin's files are incomplete: %s is missing.",
			 file);
		return false;
	}

	wchar_t *wpath = NULL;
	if (os_utf8_to_wcs_ptr(path, 0, &wpath) && wpath) {
		impl = LoadLibraryExW(wpath, NULL,
				      LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR |
					      LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
		if (!impl) /* systems without the search flags */
			impl = LoadLibraryW(wpath);
	}
	DWORD err = impl ? 0 : GetLastError();
	bfree(wpath);
	if (!impl) {
		snprintf(problem, sizeof(problem),
			 "Windows could not load %s (error %lu).", file,
			 (unsigned long)err);
		bfree(path);
		return false;
	}

	impl_set_pointer = (set_pointer_fn)sym("obs_module_set_pointer");
	impl_load = (load_fn)sym("obs_module_load");
	impl_post_load = (void_fn)sym("obs_module_post_load");
	impl_unload = (void_fn)sym("obs_module_unload");
	impl_free_locale = (void_fn)sym("obs_module_free_locale");
	impl_set_locale = (set_locale_fn)sym("obs_module_set_locale");
	impl_get_string = (get_string_fn)sym("obs_module_get_string");
	if (!impl_set_pointer || !impl_load) {
		snprintf(problem, sizeof(problem),
			 "%s is not a Smooth Media Source build.", file);
		FreeLibrary(impl);
		impl = NULL;
		impl_set_locale = NULL;
		impl_get_string = NULL;
		impl_free_locale = NULL;
		impl_post_load = NULL;
		impl_unload = NULL;
		bfree(path);
		return false;
	}
	blog(LOG_INFO, "[obs-smooth-media] loader: OBS ships FFmpeg %d "
		       "libraries, using %s",
	     abi, file);
	bfree(path);
	return true;
}

/* ------------------------------------------------------------ stand-in */

static void run_updater(void)
{
	char *rel = obs_module_file("update.ps1");
	char *abs = rel ? os_get_abs_path_ptr(rel) : NULL;
	bfree(rel);
	if (!abs) {
		ShellExecuteW(NULL, L"open",
			      L"https://github.com/sniffingpickles/"
			      L"obs-smooth-media/releases/latest",
			      NULL, NULL, SW_SHOWNORMAL);
		return;
	}
	wchar_t sysdir[MAX_PATH];
	UINT n = GetSystemDirectoryW(sysdir, MAX_PATH);
	struct dstr args = {0};
	dstr_printf(&args,
		    "-NoLogo -NoProfile -ExecutionPolicy Bypass "
		    "-WindowStyle Hidden -File \"%s\" -Force",
		    abs);
	bfree(abs);
	wchar_t *wargs = NULL;
	if (n && n < MAX_PATH &&
	    os_utf8_to_wcs_ptr(args.array, args.len, &wargs) && wargs) {
		wchar_t ps[MAX_PATH + 64];
		swprintf(ps, MAX_PATH + 64,
			 L"%ls\\WindowsPowerShell\\v1.0\\powershell.exe",
			 sysdir);
		ShellExecuteW(NULL, L"open", ps, wargs, NULL, SW_HIDE);
	}
	bfree(wargs);
	dstr_free(&args);
}

static const char *standin_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return "Smooth Media Source (needs an update)";
}

static void *standin_create(obs_data_t *settings, obs_source_t *source)
{
	UNUSED_PARAMETER(settings);
	UNUSED_PARAMETER(source);
	return bzalloc(1);
}

static void standin_destroy(void *data)
{
	bfree(data);
}

static bool standin_update_clicked(obs_properties_t *props, obs_property_t *p,
				   void *data)
{
	UNUSED_PARAMETER(props);
	UNUSED_PARAMETER(p);
	UNUSED_PARAMETER(data);
	run_updater();
	return false;
}

static obs_properties_t *standin_properties(void *data)
{
	UNUSED_PARAMETER(data);
	obs_properties_t *props = obs_properties_create();
	struct dstr d = {0};
	dstr_printf(&d,
		    "<b>Smooth Media Source can't start.</b> %s<br><br>"
		    "Your sources and their settings are safe. Click "
		    "<b>Update Smooth Media Source</b>: the updater installs "
		    "the latest version, then restart OBS.",
		    problem);
	obs_property_t *p = obs_properties_add_text(props, "sm_problem",
						    d.array, OBS_TEXT_INFO);
	obs_property_text_set_info_type(p, OBS_TEXT_INFO_ERROR);
	obs_property_text_set_info_word_wrap(p, true);
	obs_properties_add_button2(props, "sm_update",
				   "Update Smooth Media Source",
				   standin_update_clicked, NULL);
	dstr_free(&d);
	return props;
}

static struct obs_source_info standin_info = {
	.id = "smooth_media_source",
	.type = OBS_SOURCE_TYPE_INPUT,
	.output_flags = OBS_SOURCE_ASYNC_VIDEO | OBS_SOURCE_AUDIO |
			OBS_SOURCE_DO_NOT_DUPLICATE,
	.get_name = standin_name,
	.create = standin_create,
	.destroy = standin_destroy,
	.get_properties = standin_properties,
	.icon_type = OBS_ICON_TYPE_MEDIA,
};

/* -------------------------------------------------------- module calls */

MODULE_EXPORT void obs_module_set_locale(const char *loc)
{
	bfree(locale);
	locale = loc ? bstrdup(loc) : NULL;
	if (impl_set_locale)
		impl_set_locale(loc);
}

MODULE_EXPORT void obs_module_free_locale(void)
{
	if (impl_free_locale)
		impl_free_locale();
	bfree(locale);
	locale = NULL;
}

MODULE_EXPORT bool obs_module_get_string(const char *key, const char **out)
{
	return impl_get_string ? impl_get_string(key, out) : false;
}

bool obs_module_load(void)
{
	if (load_impl()) {
		impl_set_pointer(obs_current_module());
		if (impl_set_locale && locale)
			impl_set_locale(locale);
		if (impl_load())
			return true;
		blog(LOG_ERROR, "[obs-smooth-media] loader: the plugin did "
				"not start");
		return false;
	}
	blog(LOG_ERROR, "[obs-smooth-media] loader: %s Smooth Media sources "
			"stay in their scenes, but play nothing until the "
			"plugin is updated.",
	     problem);
	obs_register_source(&standin_info);
	return true;
}

void obs_module_post_load(void)
{
	if (impl_post_load)
		impl_post_load();
}

void obs_module_unload(void)
{
	/* the plugin build stays loaded: threads it started may still be
	 * winding down until the process ends */
	if (impl_unload)
		impl_unload();
}
