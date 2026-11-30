#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

typedef struct {
    char title[40];
    char detail[100];
    bool passed;
    int64_t next_poll_us;
} football_network_status_t;

// Start once after Wi-Fi initialization. Never accesses LVGL.
esp_err_t football_network_diagnostic_start(void);
football_network_status_t football_network_diagnostic_status(void);
