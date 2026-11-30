#pragma once

#include "esp_err.h"
#include "espn_data.h"

// Single network worker owns requests and cJSON. Init once after the small probe
// has freed its JSON; installs PSRAM-backed cJSON hooks for all subsequent parses.
esp_err_t football_espn_init(void);
esp_err_t football_espn_refresh(bool reconnect, char *detail, size_t size, uint32_t *wait_seconds);
football_matches_t football_espn_snapshot(void);
uint32_t football_espn_response_count(void);
