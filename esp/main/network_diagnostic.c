#include "network_diagnostic.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_netif_sntp.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "wifi_manager.h"
#include "espn_client.h"
#include "logo_cache.h"

#define ESPN_HOST "sports.core.api.espn.com"
#define STRINGIFY_VALUE(value) #value
#define STRINGIFY(value) STRINGIFY_VALUE(value)
#define ESPN_TEAM_ID STRINGIFY(CONFIG_FOOTBALL_TEAM_ID)
#define ESPN_URL "https://" ESPN_HOST "/v2/sports/soccer/teams/" ESPN_TEAM_ID
// Team response measured ~5.5 KB. Allow growth without an unbounded allocation.
// This diagnostic limit is independent of the future full-schedule reader.
#define RESPONSE_LIMIT (12 * 1024)

static const char *TAG = "network-check";
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static football_network_status_t s_status = {.title = "Waiting for Wi-Fi"};

football_network_status_t football_network_diagnostic_status(void)
{
    portENTER_CRITICAL(&s_lock);
    football_network_status_t status = s_status;
    portEXIT_CRITICAL(&s_lock);
    return status;
}

static void publish(const char *title, const char *detail, bool passed)
{
    football_network_status_t status = {.passed = passed};
    snprintf(status.title, sizeof(status.title), "%s", title);
    snprintf(status.detail, sizeof(status.detail), "%s", detail);
    portENTER_CRITICAL(&s_lock);
    s_status = status;
    portEXIT_CRITICAL(&s_lock);
    ESP_LOGI(TAG, "%s: %s", title, detail);
}

typedef struct {
    char *body;
    size_t length;
    bool oversized;
    uint32_t retry_after;
} response_t;

static esp_err_t receive_data(esp_http_client_event_t *event)
{
    response_t *response = event->user_data;
    if (event->event_id == HTTP_EVENT_ON_HEADER && !strcasecmp(event->header_key, "Retry-After")) {
        response->retry_after = football_retry_after_seconds(event->header_value, time(NULL));
    } else if (event->event_id == HTTP_EVENT_ON_CONNECTED) {
        ESP_LOGI(TAG, "TLS connected; ESPN certificate verified");
    } else if (event->event_id == HTTP_EVENT_ON_DATA && event->data_len > 0) {
        // ESP-IDF does not propagate ON_DATA callback errors. Stop retaining
        // bytes after the cap and reject the response after perform finishes.
        if (response->oversized) return ESP_OK;
        size_t size = (size_t)event->data_len;
        if (size > RESPONSE_LIMIT - response->length) {
            response->oversized = true;
            return ESP_OK;
        }
        memcpy(response->body + response->length, event->data, size);
        response->length += size;
        response->body[response->length] = '\0';
    }
    return ESP_OK;
}

static bool check_espn(uint32_t *wait_seconds)
{
    response_t response = {.body = malloc(RESPONSE_LIMIT + 1)};
    if (!response.body) {
        publish("ESPN memory error", "No response buffer\nRetry in 30 s", false);
        return false;
    }
    response.body[0] = '\0';
    publish("Checking ESPN HTTPS...", "DNS / TLS / team JSON", false);
    ESP_LOGI(TAG, "Before HTTPS: internal free=%u, largest block=%u bytes",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    esp_http_client_config_t config = {
        .url = ESPN_URL,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 10000,
        .disable_auto_redirect = true,
        .event_handler = receive_data,
        .user_data = &response,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    esp_err_t error = client ? esp_http_client_perform(client) : ESP_ERR_NO_MEM;
    int status = client ? esp_http_client_get_status_code(client) : 0;
    bool complete = error == ESP_OK && client && esp_http_client_is_complete_data_received(client);
    char detail[100];
    bool passed = false;
    if (response.oversized) {
        snprintf(detail, sizeof(detail), "Response exceeds 12 KB\nRetry in 30 s");
    } else if (error != ESP_OK) {
        snprintf(detail, sizeof(detail), "%s\nRetry in 30 s", esp_err_to_name(error));
    } else if (status != 200 || !complete) {
        snprintf(detail, sizeof(detail), "HTTP %d, %s\nRetry in 30 s", status,
                 complete ? "unexpected status" : "incomplete body");
    } else {
        // Log the raw, complete response without allocating a formatted copy.
        ESP_LOGI(TAG, "ESPN JSON (%u bytes):\n%s", (unsigned)response.length, response.body);
        cJSON *json = cJSON_ParseWithLength(response.body, response.length + 1);
        const cJSON *id = cJSON_GetObjectItemCaseSensitive(json, "id");
        passed = cJSON_IsString(id) && strcmp(id->valuestring, ESPN_TEAM_ID) == 0;
        if (passed) {
            snprintf(detail, sizeof(detail), "HTTP 200, %u bytes\nTeam JSON verified",
                     (unsigned)response.length);
        } else {
            snprintf(detail, sizeof(detail), "Unexpected team JSON\nRetry in 30 s");
        }
        cJSON_Delete(json);
    }
    ESP_LOGI(TAG, "ESPN result: HTTP %d, %u bytes, complete=%d, error=%s",
             status, (unsigned)response.length, complete, esp_err_to_name(error));
    if (client) esp_http_client_cleanup(client);
    free(response.body);
    if (status == 403 || status == 429) {
        *wait_seconds = football_error_wait(status, response.retry_after, 1);
        snprintf(detail, sizeof(detail), "HTTP %d; cooldown %lu s", status, (unsigned long)*wait_seconds);
    }
    publish(passed ? "ESPN HTTPS OK" : "ESPN check failed", detail, passed);
    return passed;
}

static void diagnostic_task(void *arg)
{
    bool time_ready = false;
    bool sntp_initialized = false;
    bool probe_ready = false;
    bool espn_ready = false;
    bool reconnect = true;
    int64_t probe_not_before = 0;
    setenv("TZ", "EST5EDT,M3.2.0,M11.1.0", 1);
    tzset();
    for (;;) {
        if (!football_wifi_wait_connected(pdMS_TO_TICKS(1000))) continue;
        uint32_t wait_seconds = 30;
        if (!time_ready) {
            publish("Synchronizing time...", "NTP: pool.ntp.org\nWaiting up to 20 s", false);
            esp_err_t error;
            if (!sntp_initialized) {
                esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
                error = esp_netif_sntp_init(&config);
                sntp_initialized = error == ESP_OK;
            } else {
                error = esp_netif_sntp_start();
            }
            if (error == ESP_OK) error = esp_netif_sntp_sync_wait(pdMS_TO_TICKS(20000));
            time_ready = error == ESP_OK;
            if (time_ready) {
                time_t now = time(NULL);
                struct tm local;
                localtime_r(&now, &local);
                char text[48];
                strftime(text, sizeof(text), "%Y-%m-%d %H:%M:%S %Z", &local);
                publish("Time synchronized", text, false);
            } else {
                char text[100];
                snprintf(text, sizeof(text), "%s\nRetry in 30 s", esp_err_to_name(error));
                publish("Time sync failed", text, false);
            }
        }
        if (time_ready && football_wifi_status().phase == FOOTBALL_WIFI_CONNECTED) {
            if (!probe_ready) {
                int64_t remaining = probe_not_before - esp_timer_get_time();
                if (remaining > 0) wait_seconds = (uint32_t)((remaining + 999999) / 1000000);
                else {
                    probe_ready = check_espn(&wait_seconds);
                    if (!probe_ready) probe_not_before = esp_timer_get_time() + (int64_t)wait_seconds * 1000000;
                }
            }
            if (probe_ready && !espn_ready) {
                esp_err_t error = football_espn_init();
                espn_ready = error == ESP_OK;
                if (!espn_ready) publish("ESPN needs PSRAM", esp_err_to_name(error), false);
            }
            if (espn_ready) {
                char detail[100];
                publish("Updating ESPN matches...", "Schedules / match data", false);
                esp_err_t error = football_espn_refresh(reconnect, detail, sizeof(detail), &wait_seconds);
                publish(error == ESP_OK ? "ESPN match data OK" : "ESPN refresh failed", detail, error == ESP_OK);
                if (error == ESP_OK) {
                    football_matches_t matches = football_espn_snapshot();
                    football_logos_refresh(&matches);
                }
                reconnect = false;
            }
        }
        // One worker owns probe, schedules and event polling. Reconnection
        // refreshes discovery, while the client preserves server cooldowns.
        portENTER_CRITICAL(&s_lock);
        s_status.next_poll_us = esp_timer_get_time() + (int64_t)wait_seconds * 1000000;
        portEXIT_CRITICAL(&s_lock);
        for (uint32_t i = 0; i < wait_seconds; ++i) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            if (football_wifi_status().phase != FOOTBALL_WIFI_CONNECTED) {
                publish("Waiting for Wi-Fi", "ESPN check pending", false);
                reconnect = true;
                break;
            }
        }
    }
}

esp_err_t football_network_diagnostic_start(void)
{
    return xTaskCreate(diagnostic_task, "network_check", 12288, NULL, 4, NULL) == pdPASS
        ? ESP_OK : ESP_ERR_NO_MEM;
}
