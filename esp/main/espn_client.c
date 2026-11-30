#include "espn_client.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_psram.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "sdkconfig.h"

#define SITE_BASE "https://site.api.espn.com/apis/site/v2/sports/soccer/"
#define SCHEDULE_LIMIT (512 * 1024)
#define EVENT_LIMIT (96 * 1024)
#define JSON_BUDGET (1024 * 1024)
#define PSRAM_CAPS (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#define US_PER_SECOND INT64_C(1000000)

static const char *TAG = "espn";
static char s_team_id[24];
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static football_matches_t s_matches;
static bool s_have_snapshot;
static int64_t s_schedule_due;
static int64_t s_not_before;
static unsigned s_failures;
static uint32_t s_responses;
static size_t s_json_used, s_json_peak;

football_matches_t football_espn_snapshot(void)
{
    portENTER_CRITICAL(&s_lock);
    football_matches_t snapshot = s_matches;
    portEXIT_CRITICAL(&s_lock);
    return snapshot;
}

uint32_t football_espn_response_count(void)
{
    portENTER_CRITICAL(&s_lock);
    uint32_t count = s_responses;
    portEXIT_CRITICAL(&s_lock);
    return count;
}

static void store(const football_matches_t *matches)
{
    portENTER_CRITICAL(&s_lock);
    s_matches = *matches;
    portEXIT_CRITICAL(&s_lock);
}

// cJSON uses only these hooks on the single network worker. Account allocator
// block sizes so a growing JSON tree cannot exhaust the entire PSRAM heap.
static void *json_alloc(size_t size)
{
    if (size > JSON_BUDGET - s_json_used) return NULL;
    void *block = heap_caps_malloc(size, PSRAM_CAPS);
    if (!block) return NULL;
    size_t actual = heap_caps_get_allocated_size(block);
    if (actual > JSON_BUDGET - s_json_used) {
        free(block);
        return NULL;
    }
    s_json_used += actual;
    if (s_json_used > s_json_peak) s_json_peak = s_json_used;
    return block;
}

static void json_free(void *block)
{
    if (!block) return;
    s_json_used -= heap_caps_get_allocated_size(block);
    free(block);
}

esp_err_t football_espn_init(void)
{
    if (!esp_psram_is_initialized()) {
        ESP_LOGE(TAG, "PSRAM unavailable; enable Quad SPI RAM in menuconfig");
        return ESP_ERR_INVALID_STATE;
    }
    ESP_LOGI(TAG, "PSRAM detected=%u, free=%u, largest block=%u bytes",
             (unsigned)esp_psram_get_size(), (unsigned)heap_caps_get_free_size(PSRAM_CAPS),
             (unsigned)heap_caps_get_largest_free_block(PSRAM_CAPS));
    void *probe = heap_caps_malloc(SCHEDULE_LIMIT + 1, PSRAM_CAPS);
    if (!probe) return ESP_ERR_NO_MEM;
    free(probe);
    cJSON_Hooks hooks = {.malloc_fn = json_alloc, .free_fn = json_free};
    cJSON_InitHooks(&hooks);
    snprintf(s_team_id, sizeof(s_team_id), "%d", CONFIG_FOOTBALL_TEAM_ID);
    ESP_LOGI(TAG, "Team %s; live interval=%d s; scheduled idle=1 h; no fixture=4 h",
             s_team_id, CONFIG_FOOTBALL_ESPN_POLL_SECONDS);
    return ESP_OK;
}

typedef struct {
    char *body;
    size_t length, limit;
    bool oversized;
    int status;
    uint32_t retry_after;
} response_t;

static esp_err_t receive(esp_http_client_event_t *event)
{
    response_t *response = event->user_data;
    if (event->event_id == HTTP_EVENT_ON_HEADER &&
        !strcasecmp(event->header_key, "Retry-After")) {
        response->retry_after = football_retry_after_seconds(event->header_value, time(NULL));
    } else if (event->event_id == HTTP_EVENT_ON_DATA && event->data_len > 0 && !response->oversized) {
        size_t bytes = (size_t)event->data_len;
        if (bytes > response->limit - response->length) response->oversized = true;
        else {
            memcpy(response->body + response->length, event->data, bytes);
            response->length += bytes;
            response->body[response->length] = '\0';
        }
    }
    return ESP_OK;
}

// Fetch one bounded body, release TLS, then parse it. The caller frees the tree
// before the next request, keeping the two schedule trees out of RAM together.
static esp_err_t fetch_json(const char *url, size_t limit, response_t *response, cJSON **json)
{
    *response = (response_t){.limit = limit};
    *json = NULL;
    response->body = heap_caps_malloc(limit + 1, PSRAM_CAPS);
    if (!response->body) return ESP_ERR_NO_MEM;
    response->body[0] = '\0';
    ESP_LOGI(TAG, "GET %s", url);
    esp_http_client_config_t config = {
        .url = url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 15000,
        .disable_auto_redirect = true,
        .event_handler = receive,
        .user_data = response,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    esp_err_t error = client ? esp_http_client_perform(client) : ESP_ERR_NO_MEM;
    if (client) {
        response->status = esp_http_client_get_status_code(client);
        if (error == ESP_OK && !esp_http_client_is_complete_data_received(client)) error = ESP_FAIL;
        esp_http_client_cleanup(client);
    }
    if (response->status != 200 || response->oversized) error = ESP_FAIL;
    if (error == ESP_OK) {
        s_json_peak = 0;
        *json = cJSON_ParseWithLengthOpts(response->body, response->length + 1, NULL, true);
        if (!*json) error = ESP_FAIL;
        else {
            portENTER_CRITICAL(&s_lock);
            ++s_responses;
            portEXIT_CRITICAL(&s_lock);
        }
        ESP_LOGI(TAG, "JSON peak=%u / %u bytes", (unsigned)s_json_peak, JSON_BUDGET);
    }
    ESP_LOGI(TAG, "HTTP %d, body=%u / %u bytes, result=%s%s",
             response->status, (unsigned)response->length, (unsigned)limit,
             esp_err_to_name(error), response->oversized ? " (oversized)" : "");
    free(response->body);
    response->body = NULL;
    return error;
}

static void log_match(const char *label, const football_match_t *match)
{
    if (!match->valid) {
        ESP_LOGI(TAG, "%s: none published", label);
        return;
    }
    char kickoff[48];
    football_format_kickoff(match, kickoff, sizeof(kickoff));
    ESP_LOGI(TAG, "%s: event=%s league=%s | %s (%s) %s - %s %s (%s) | %s | clock=%s | kickoff=%s",
             label, match->id, match->league, match->home.name, match->home.abbreviation,
             match->home.score, match->away.score, match->away.name, match->away.abbreviation,
             match->status, match->clock, kickoff);
    ESP_LOGI(TAG, "%s logos: home=%s away=%s", label, match->home.logo_url, match->away.logo_url);
}

static esp_err_t discover(football_matches_t *candidate, response_t *response)
{
    memset(candidate, 0, sizeof(*candidate));
    unsigned events = 0;
    int previous_season = 0;
    for (unsigned fixtures = 0; fixtures < 2; ++fixtures) {
        char url[200];
        snprintf(url, sizeof(url), SITE_BASE "all/teams/%s/schedule%s",
                 s_team_id, fixtures ? "?fixture=true" : "");
        cJSON *json;
        esp_err_t error = fetch_json(url, SCHEDULE_LIMIT, response, &json);
        if (error != ESP_OK) return error;
        if (!fixtures) {
            const cJSON *season = cJSON_GetObjectItemCaseSensitive(json, "season");
            const cJSON *year = cJSON_GetObjectItemCaseSensitive(season, "year");
            if (cJSON_IsNumber(year)) previous_season = year->valueint - 1;
        }
        bool valid = football_merge_schedule(json, s_team_id, time(NULL), candidate, &events);
        cJSON_Delete(json);
        if (!valid) return ESP_ERR_INVALID_RESPONSE;
    }
    // The new season's results can be empty. Look back one published season,
    // once, so the last result can survive the summer break on a cold boot.
    if (!candidate->current.valid && previous_season >= 1970 && previous_season <= 2100) {
        char url[200];
        snprintf(url, sizeof(url), SITE_BASE "all/teams/%s/schedule?season=%d", s_team_id, previous_season);
        cJSON *json;
        esp_err_t error = fetch_json(url, SCHEDULE_LIMIT, response, &json);
        if (error != ESP_OK) return error;
        bool valid = football_merge_schedule(json, s_team_id, time(NULL), candidate, &events);
        cJSON_Delete(json);
        if (!valid) return ESP_ERR_INVALID_RESPONSE;
    }
    ESP_LOGI(TAG, "Discovery: %u usable events across results/fixtures", events);
    return ESP_OK;
}

static uint32_t seconds_until(int64_t deadline)
{
    int64_t difference = deadline - esp_timer_get_time();
    return difference > 0 ? (uint32_t)((difference + US_PER_SECOND - 1) / US_PER_SECOND) : 0;
}

esp_err_t football_espn_refresh(bool reconnect, char *detail, size_t size, uint32_t *wait_seconds)
{
    uint32_t cooldown = seconds_until(s_not_before);
    if (cooldown) {
        *wait_seconds = cooldown;
        snprintf(detail, size, "ESPN cooldown: %lu s\nCached data retained", (unsigned long)cooldown);
        return ESP_ERR_TIMEOUT;
    }
    football_matches_t candidate = football_espn_snapshot();
    response_t response = {0};
    esp_err_t error = ESP_OK;
    bool discovery = reconnect || !s_have_snapshot || !seconds_until(s_schedule_due);
    if (discovery) {
        error = discover(&candidate, &response);
        if (error == ESP_OK) {
            unsigned hours = candidate.next.valid ? 1 : 4;
            s_schedule_due = esp_timer_get_time() + (int64_t)hours * 3600 * US_PER_SECOND;
        }
    } else {
        const football_match_t *target = candidate.current.valid && candidate.current.state == FOOTBALL_MATCH_LIVE
            ? &candidate.current : &candidate.next;
        if (!target->valid || !target->league[0]) {
            // This path is only expected if an event disappears or changes schema.
            error = ESP_ERR_INVALID_RESPONSE;
            s_schedule_due = 0;
        } else {
            football_match_t old = *target;
            char url[200];
            snprintf(url, sizeof(url), SITE_BASE "%s/scoreboard/%s", old.league, old.id);
            cJSON *json;
            error = fetch_json(url, EVENT_LIMIT, &response, &json);
            if (error == ESP_OK) {
                football_match_t updated;
                bool valid = football_parse_event(json, s_team_id, old.league, &updated) &&
                             !strcmp(updated.id, old.id);
                cJSON_Delete(json);
                if (!valid) error = ESP_ERR_INVALID_RESPONSE;
                else {
                    if (updated.state == FOOTBALL_MATCH_LIVE || updated.state == FOOTBALL_MATCH_FINAL) {
                        candidate.current = updated;
                    } else if (candidate.current.valid && !strcmp(candidate.current.id, old.id)) {
                        candidate.current.valid = false;
                    }
                    if (candidate.next.valid && !strcmp(candidate.next.id, old.id)) {
                        if (updated.state == FOOTBALL_MATCH_SCHEDULED) candidate.next = updated;
                        else candidate.next.valid = false;
                    }
                    if (old.state != updated.state) s_schedule_due = 0;
                }
            } else if (response.status == 404) {
                s_schedule_due = 0; // Rediscover moved/rescheduled event IDs on retry.
            }
        }
    }
    if (error != ESP_OK) {
        s_failures++;
        uint32_t delay = football_error_wait(response.status, response.retry_after, s_failures);
        s_not_before = esp_timer_get_time() + (int64_t)delay * US_PER_SECOND;
        *wait_seconds = delay;
        // Publish only the stale flag; retain both last-good records atomically.
        candidate = football_espn_snapshot();
        candidate.stale = true;
        store(&candidate);
        snprintf(detail, size, "HTTP %d / %s\nRetry %lu s; cached data", response.status,
                 esp_err_to_name(error), (unsigned long)delay);
        ESP_LOGW(TAG, "Refresh failed; keeping cache. Retry in %lu s (HTTP %d, %s)",
                 (unsigned long)delay, response.status, esp_err_to_name(error));
        return error;
    }
    s_failures = 0;
    candidate.stale = false;
    candidate.updated_at = time(NULL);
    store(&candidate);
    s_have_snapshot = true;
    log_match("CURRENT/RECENT", &candidate.current);
    log_match("NEXT", &candidate.next);
    uint32_t delay = football_poll_seconds(&candidate, time(NULL), CONFIG_FOOTBALL_ESPN_POLL_SECONDS);
    uint32_t schedule_wait = seconds_until(s_schedule_due);
    if (!schedule_wait) delay = 1; // Discover the next fixture just after a state transition.
    else if (schedule_wait < delay) delay = schedule_wait;
    *wait_seconds = delay;
    snprintf(detail, size, "Matches logged\nNext update in %lu s", (unsigned long)delay);
    ESP_LOGI(TAG, "Next check=%lu s; internal free=%u; PSRAM free=%u; JSON retained=%u",
             (unsigned long)delay,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_free_size(PSRAM_CAPS), (unsigned)s_json_used);
    return ESP_OK;
}
