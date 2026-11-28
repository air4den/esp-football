#pragma once

#include "lvgl.h"
#include "espn_data.h"
#include "network_diagnostic.h"
#include "wifi_manager.h"

// All calls, including logo detachment, require the LVGL port lock.
void football_ui_create(lv_obj_t *screen);
const char *football_ui_next_mode(void);
void football_ui_render(const football_matches_t *matches,
                        const football_wifi_status_t *wifi,
                        const football_network_status_t *network);
void football_ui_detach_logo(const lv_image_dsc_t *image);
