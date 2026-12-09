#pragma once

#include "smooth-media-source.h"

/* the properties page (sm-props.c) */
obs_properties_t *sm_properties(void *data);

/* defaults of the page's own settings (profile, show_advanced) */
void sm_props_defaults(obs_data_t *settings);

/* Sources saved before latency profiles existed keep their values: marks
 * them Custom. */
void sm_props_migrate(obs_data_t *settings);

/* Buffer, adaptive, maximum, catch-up and jump values from the chosen
 * profile, or from the sliders for Custom. */
void sm_props_tuning(obs_data_t *settings, struct sm_tuning *t);
