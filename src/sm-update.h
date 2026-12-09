#pragma once

#include <stdbool.h>
#include <stddef.h>

/* Checks GitHub once, in the background, for a newer release. Set the
 * environment variable SMOOTH_MEDIA_NO_UPDATE_CHECK to turn it off. */
void sm_update_check_start(void);
void sm_update_check_stop(void);

/* True when a newer release was found; copies its version and page. */
bool sm_update_available(char *version, size_t version_size, char *url,
			 size_t url_size);

/* Runs the bundled updater (update.ps1), which downloads the installer and
 * asks before installing. force: reinstall even when up to date, which also
 * moves an install to the plugin folder OBS expects. Without the updater it
 * opens the releases page. */
bool sm_update_launch(bool force);

/* Opens an https://github.com/ or https://IRLhosting.com page. */
void sm_open_url(const char *url);

#define SM_REPO_URL     "https://github.com/sniffingpickles/obs-smooth-media"
#define SM_RELEASES_URL SM_REPO_URL "/releases/latest"
#define SM_GUIDE_URL    SM_REPO_URL "#use-it"
#define SM_ISSUES_URL   SM_REPO_URL "/issues"
