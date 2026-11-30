#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "freertos/FreeRTOS.h"

typedef enum {
    FOOTBALL_WIFI_NOT_CONFIGURED,
    FOOTBALL_WIFI_CONNECTING,
    FOOTBALL_WIFI_CONNECTED,
    FOOTBALL_WIFI_RETRYING,
} football_wifi_phase_t;

typedef struct {
    football_wifi_phase_t phase;
} football_wifi_status_t;

// Call once, after NVS initialization. Returns without waiting for a connection.
esp_err_t football_wifi_start(void);
football_wifi_status_t football_wifi_status(void);
bool football_wifi_wait_connected(TickType_t timeout);
