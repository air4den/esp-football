#include "wifi_manager.h"

#include <stdio.h>
#include <string.h>
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#define CONNECTED_BIT BIT0
#define DISCONNECTED_BIT BIT1
#define CONNECT_TIMEOUT_MS 30000
#define MAX_RETRY_SECONDS 30

static const char *TAG = "wifi-manager";
static EventGroupHandle_t s_events;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static football_wifi_status_t s_status = {
    .phase = FOOTBALL_WIFI_NOT_CONFIGURED,
};
static esp_event_handler_instance_t s_wifi_handler;
static esp_event_handler_instance_t s_ip_handler;

football_wifi_status_t football_wifi_status(void)
{
    portENTER_CRITICAL(&s_lock);
    football_wifi_status_t status = s_status;
    portEXIT_CRITICAL(&s_lock);
    return status;
}

const char *football_wifi_reason_name(int reason)
{
    switch (reason) {
    case 0: return "Waiting for network";
    case WIFI_REASON_NO_AP_FOUND: return "Hotspot not found";
    case WIFI_REASON_AUTH_FAIL: return "Authentication failed";
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT: return "Check password/security";
    case WIFI_REASON_BEACON_TIMEOUT: return "Hotspot signal lost";
    case WIFI_REASON_ASSOC_FAIL: return "Association failed";
    default: return "Connection interrupted";
    }
}

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = data;
        char ip[16] = {0};
        snprintf(ip, sizeof(ip), IPSTR, IP2STR(&event->ip_info.ip));
        portENTER_CRITICAL(&s_lock);
        s_status.phase = FOOTBALL_WIFI_CONNECTED;
        s_status.retry_seconds = 0;
        s_status.disconnect_reason = 0;
        memcpy(s_status.ip, ip, sizeof(ip));
        portEXIT_CRITICAL(&s_lock);
        xEventGroupSetBits(s_events, CONNECTED_BIT);
        ESP_LOGI(TAG, "Connected, IP: %s", ip);
    } else if ((base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) ||
               (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP)) {
        int reason = 0;
        if (base == WIFI_EVENT) {
            reason = ((wifi_event_sta_disconnected_t *)data)->reason;
        }
        portENTER_CRITICAL(&s_lock);
        s_status.phase = FOOTBALL_WIFI_RETRYING;
        s_status.disconnect_reason = reason;
        s_status.ip[0] = '\0';
        portEXIT_CRITICAL(&s_lock);
        xEventGroupClearBits(s_events, CONNECTED_BIT);
        if (base == IP_EVENT) {
            // Re-associate to restart DHCP rather than remain linked without IP.
            esp_wifi_disconnect();
        }
        xEventGroupSetBits(s_events, DISCONNECTED_BIT);
        ESP_LOGW(TAG, "Network lost: %s (reason=%d)",
                 base == IP_EVENT ? "IP address lost" : football_wifi_reason_name(reason), reason);
    }
}

static void connection_task(void *arg)
{
    unsigned backoff = 1;
    for (;;) {
        xEventGroupClearBits(s_events, CONNECTED_BIT | DISCONNECTED_BIT);
        portENTER_CRITICAL(&s_lock);
        s_status.phase = FOOTBALL_WIFI_CONNECTING;
        s_status.retry_seconds = 0;
        s_status.attempts++;
        uint32_t attempt = s_status.attempts;
        portEXIT_CRITICAL(&s_lock);
        ESP_LOGI(TAG, "Connecting, attempt %lu", (unsigned long)attempt);

        esp_err_t err = esp_wifi_connect();
        EventBits_t bits = 0;
        if (err == ESP_OK) {
            bits = xEventGroupWaitBits(s_events, CONNECTED_BIT | DISCONNECTED_BIT,
                                       pdFALSE, pdFALSE, pdMS_TO_TICKS(CONNECT_TIMEOUT_MS));
        } else {
            ESP_LOGW(TAG, "Connect request: %s", esp_err_to_name(err));
        }
        if ((bits & CONNECTED_BIT) && !(bits & DISCONNECTED_BIT)) {
            backoff = 1;
            xEventGroupWaitBits(s_events, DISCONNECTED_BIT, pdFALSE, pdFALSE, portMAX_DELAY);
        } else if (err == ESP_OK && bits == 0) {
            ESP_LOGW(TAG, "No IP within %d seconds; reconnecting", CONNECT_TIMEOUT_MS / 1000);
            esp_wifi_disconnect();
        }

        portENTER_CRITICAL(&s_lock);
        s_status.phase = FOOTBALL_WIFI_RETRYING;
        s_status.ip[0] = '\0';
        portEXIT_CRITICAL(&s_lock);
        xEventGroupClearBits(s_events, CONNECTED_BIT);
        ESP_LOGI(TAG, "Retrying in %u seconds", backoff);
        for (unsigned remaining = backoff; remaining > 0; --remaining) {
            portENTER_CRITICAL(&s_lock);
            s_status.retry_seconds = remaining;
            portEXIT_CRITICAL(&s_lock);
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
        backoff = backoff < MAX_RETRY_SECONDS / 2 ? backoff * 2 : MAX_RETRY_SECONDS;
    }
}

bool football_wifi_wait_connected(TickType_t timeout)
{
    if (!s_events) return false;
    EventBits_t bits = xEventGroupWaitBits(s_events, CONNECTED_BIT, pdFALSE, pdFALSE, timeout);
    return (bits & CONNECTED_BIT) && football_wifi_status().phase == FOOTBALL_WIFI_CONNECTED;
}

esp_err_t football_wifi_start(void)
{
    s_events = xEventGroupCreate();
    if (!s_events) return ESP_ERR_NO_MEM;

    const char *ssid = CONFIG_FOOTBALL_WIFI_SSID;
    const char *password = CONFIG_FOOTBALL_WIFI_PASSWORD;
    size_t ssid_len = strlen(ssid), pass_len = strlen(password);
    if (!ssid_len || ssid_len > 32 || pass_len > 64 ||
        (pass_len > 0 && pass_len < 8)) {
        ESP_LOGE(TAG, "Configure hotspot SSID/password in ESP Football Config (menuconfig)");
        return ESP_OK; // Keep diagnostic UI/input alive with a configuration message.
    }
    if (pass_len == 64 && strspn(password, "0123456789abcdefABCDEF") != 64) {
        ESP_LOGE(TAG, "A 64-character password must be a hexadecimal WPA key");
        return ESP_OK;
    }

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    if (!esp_netif_create_default_wifi_sta()) return ESP_ERR_NO_MEM;
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL, &s_wifi_handler));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL, &s_ip_handler));

    wifi_config_t config = {0};
    memcpy(config.sta.ssid, ssid, ssid_len);
    memcpy(config.sta.password, password, pass_len);
    config.sta.threshold.authmode = pass_len ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    // Credentials come from the build configuration, not a stale driver NVS entry.
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &config));
    ESP_ERROR_CHECK(esp_wifi_start());
    if (xTaskCreate(connection_task, "wifi-connect", 4096, NULL, 4, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
