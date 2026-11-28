#pragma once

#include "espn_data.h"
#include "lvgl.h"

// Network worker only. Downloads outside the LVGL lock; publishes images under it.
void football_logos_refresh(const football_matches_t *matches);
// UI only, while holding the LVGL lock. Descriptor remains owned by the cache.
const lv_image_dsc_t *football_logo_find(const football_team_t *team);
