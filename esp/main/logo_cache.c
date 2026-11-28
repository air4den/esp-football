#include "logo_cache.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "esp_timer.h"
#include "football_ui.h"
#include "src/libs/lodepng/lodepng.h"
#include "src/misc/cache/instance/lv_image_cache.h"

#define CACHE_SIZE 4
#define LOGO_BYTES (16 * 1024)
#define LOGO_SIDE 64
#define PSRAM_CAPS (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)

typedef struct {
    char id[24];
    char url[256];
    lv_image_dsc_t image;
    uint8_t *pixels;
    int64_t retry_at;
} logo_t;

static logo_t s_cache[CACHE_SIZE];
static int64_t s_cdn_retry_at;
static const char *TAG = "logos";

const lv_image_dsc_t *football_logo_find(const football_team_t *team)
{
    for (unsigned i = 0; i < CACHE_SIZE; ++i) {
        const logo_t *logo = &s_cache[i];
        if (logo->pixels && !strcmp(logo->id, team->id) && !strcmp(logo->url, team->logo_url)) {
            return &logo->image;
        }
    }
    return NULL;
}

typedef struct {
    uint8_t *png;
    size_t length;
    bool oversized;
    uint32_t retry_after;
} download_t;

static esp_err_t receive(esp_http_client_event_t *event)
{
    download_t *download = event->user_data;
    if (event->event_id == HTTP_EVENT_ON_HEADER && !strcasecmp(event->header_key, "Retry-After")) {
        download->retry_after = football_retry_after_seconds(event->header_value, time(NULL));
    } else if (event->event_id == HTTP_EVENT_ON_DATA && event->data_len > 0 && !download->oversized) {
        size_t bytes = (size_t)event->data_len;
        if (bytes > LOGO_BYTES - download->length) download->oversized = true;
        else {
            memcpy(download->png + download->length, event->data, bytes);
            download->length += bytes;
        }
    }
    return ESP_OK;
}

static uint32_t big_endian(const uint8_t *bytes)
{
    return ((uint32_t)bytes[0] << 24) | ((uint32_t)bytes[1] << 16) |
           ((uint32_t)bytes[2] << 8) | bytes[3];
}

// Short CPU-only operation under the LVGL lock because LodePNG uses lv_malloc.
// Validate dimensions before decoding; never expand a full 500px logo on-device.
static uint8_t *decode(const download_t *download, unsigned *width, unsigned *height)
{
    static const uint8_t signature[] = {137, 80, 78, 71, 13, 10, 26, 10};
    const uint8_t *png = download->png;
    if (download->length < 24 || memcmp(png, signature, sizeof(signature)) || memcmp(png + 12, "IHDR", 4)) return NULL;
    *width = big_endian(png + 16);
    *height = big_endian(png + 20);
    if (!*width || !*height || *width > LOGO_SIDE || *height > LOGO_SIDE) return NULL;
    // LVGL's bundled LodePNG returns an lv_draw_buf_t, not a raw byte array.
    lv_draw_buf_t *decoded = NULL;
    LodePNGState state;
    lodepng_state_init(&state);
    state.decoder.read_text_chunks = 0;
    state.decoder.max_icc_size = 4096;
    state.info_raw.colortype = LCT_RGBA;
    state.info_raw.bitdepth = 8;
    unsigned error = lodepng_decode((unsigned char **)&decoded, width, height, &state, png, download->length);
    lodepng_state_cleanup(&state);
    uint8_t *pixels = NULL;
    if (!error && decoded && *width <= LOGO_SIDE && *height <= LOGO_SIDE) {
        const uint8_t *rgba = decoded->data;
        size_t bytes = (size_t)*width * *height * 4;
        pixels = heap_caps_malloc(bytes, PSRAM_CAPS);
        if (pixels) {
            // LodePNG RGBA -> LVGL little-endian ARGB8888 (BGRA bytes).
            for (size_t i = 0; i < bytes; i += 4) {
                pixels[i] = rgba[i + 2];
                pixels[i + 1] = rgba[i + 1];
                pixels[i + 2] = rgba[i];
                pixels[i + 3] = rgba[i + 3];
            }
        }
    }
    if (decoded) lv_draw_buf_destroy(decoded);
    if (error) ESP_LOGW(TAG, "PNG decode failed: %u", error);
    return pixels;
}

static bool same(const logo_t *logo, const football_team_t *team)
{
    return !strcmp(logo->id, team->id) && !strcmp(logo->url, team->logo_url);
}

void football_logos_refresh(const football_matches_t *matches)
{
    const football_team_t *teams[CACHE_SIZE];
    unsigned count = 0;
    const football_match_t *selected[] = {&matches->current, &matches->next};
    for (unsigned m = 0; m < 2; ++m) {
        if (!selected[m]->valid) continue;
        teams[count++] = &selected[m]->home;
        teams[count++] = &selected[m]->away;
    }
    // Eviction detaches every LVGL reference before freeing the pixel buffer.
    lvgl_port_lock(0);
    for (unsigned i = 0; i < CACHE_SIZE; ++i) {
        bool wanted = false;
        for (unsigned j = 0; j < count; ++j) if (same(&s_cache[i], teams[j])) wanted = true;
        if (!wanted && s_cache[i].id[0]) {
            football_ui_detach_logo(&s_cache[i].image);
            lv_image_cache_drop(&s_cache[i].image);
            free(s_cache[i].pixels);
            memset(&s_cache[i], 0, sizeof(s_cache[i]));
        }
    }
    lvgl_port_unlock();

    for (unsigned j = 0; j < count; ++j) {
        if (esp_timer_get_time() < s_cdn_retry_at) break;
        const football_team_t *team = teams[j];
        // Resize only known ESPN logo paths; arbitrary/off-site URLs use text.
        static const char prefix[] = "https://a.espncdn.com";
        if (strncmp(team->logo_url, prefix, sizeof(prefix) - 1)) continue;
        const char *path = team->logo_url + sizeof(prefix) - 1;
        if (strncmp(path, "/i/teamlogos/soccer/", 19) || strpbrk(path, "?&#")) continue;
        logo_t *entry = NULL;
        for (unsigned i = 0; i < CACHE_SIZE; ++i) if (same(&s_cache[i], team)) entry = &s_cache[i];
        if (!entry) {
            for (unsigned i = 0; i < CACHE_SIZE; ++i) if (!s_cache[i].id[0]) { entry = &s_cache[i]; break; }
            if (!entry) continue;
            lvgl_port_lock(0);
            snprintf(entry->id, sizeof(entry->id), "%s", team->id);
            snprintf(entry->url, sizeof(entry->url), "%s", team->logo_url);
            lvgl_port_unlock();
        }
        if (entry->pixels || esp_timer_get_time() < entry->retry_at) continue;
        char url[384];
        snprintf(url, sizeof(url), "https://a.espncdn.com/combiner/i?img=%s&w=64&h=64", path);
        download_t download = {.png = heap_caps_malloc(LOGO_BYTES, PSRAM_CAPS)};
        if (!download.png) continue;
        esp_http_client_config_t config = {
            .url = url, .crt_bundle_attach = esp_crt_bundle_attach,
            .timeout_ms = 10000, .disable_auto_redirect = true,
            .event_handler = receive, .user_data = &download,
        };
        ESP_LOGI(TAG, "GET 64px logo for %s (%s)", team->name, team->id);
        esp_http_client_handle_t client = esp_http_client_init(&config);
        esp_err_t error = client ? esp_http_client_perform(client) : ESP_ERR_NO_MEM;
        int status = client ? esp_http_client_get_status_code(client) : 0;
        bool complete = error == ESP_OK && client && esp_http_client_is_complete_data_received(client);
        if (client) esp_http_client_cleanup(client);
        unsigned width = 0, height = 0;
        uint8_t *pixels = NULL;
        if (complete && status == 200 && !download.oversized) {
            lvgl_port_lock(0);
            pixels = decode(&download, &width, &height);
            if (pixels) {
                entry->image = (lv_image_dsc_t){
                    .header = {.magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_ARGB8888,
                               .w = width, .h = height, .stride = width * 4},
                    .data_size = width * height * 4, .data = pixels,
                };
                entry->pixels = pixels;
            }
            lvgl_port_unlock();
        }
        free(download.png);
        if (pixels) ESP_LOGI(TAG, "Cached %s: %ux%u, %u PNG bytes", team->id, width, height, (unsigned)download.length);
        else {
            uint32_t delay = football_error_wait(status, download.retry_after, 6);
            entry->retry_at = esp_timer_get_time() + (int64_t)delay * 1000000;
            if (status == 403 || status == 429) s_cdn_retry_at = entry->retry_at;
            ESP_LOGW(TAG, "Logo %s unavailable (HTTP %d, %s); using abbreviation, retry >=%lu s",
                     team->id, status, esp_err_to_name(error), (unsigned long)delay);
        }
    }
}
