#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "driver/gpio.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lvgl_port.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_http_client.h"
#include "esp_sntp.h"
#include "nvs_flash.h"
#include "cJSON.h"
#include "lvgl.h"
#include "sdkconfig.h"
#include <string.h>
#include <stdio.h>
#include <time.h>

// ── Pin Definitions ───────────────────────────────────────────────────────────
#define LCD_HOST       SPI2_HOST
#define PIN_NUM_PWR    7
#define PIN_NUM_SCK    36
#define PIN_NUM_MOSI   35
#define PIN_NUM_CS     42
#define PIN_NUM_DC     40
#define PIN_NUM_RST    41
#define PIN_NUM_BKLT   45

// ── WiFi config (set in sdkconfig.defaults.local) ─────────────────────────────
#define WIFI_SSID      CONFIG_FOOTBALL_WIFI_SSID
#define WIFI_PASS      CONFIG_FOOTBALL_WIFI_PASSWORD
#define LAMBDA_URL     CONFIG_FOOTBALL_LAMBDA_URL
#define WIFI_MAX_RETRY 10

// ── Button pin (D5 = GPIO5 by default, override via Kconfig) ─────────────────
#define BTN_GPIO       CONFIG_FOOTBALL_BUTTON_GPIO

// ── WiFi event group ──────────────────────────────────────────────────────────
#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT      BIT1

static EventGroupHandle_t s_wifi_event_group;
static int s_retry_num = 0;
static const char *TAG = "esp-football";

// ── Display mode ──────────────────────────────────────────────────────────────
typedef enum {
    MODE_COMPACT    = 0,   // logo boxes + score + abbr (original layout)
    MODE_SCOREBOARD = 1,   // 2-line text: home name|score|time / away name|match clock
    MODE_COUNT      = 2,
} display_mode_t;

static volatile display_mode_t s_display_mode = MODE_COMPACT;

// Debounce: last press timestamp in ms
static volatile int64_t s_last_btn_ms = 0;
#define BTN_DEBOUNCE_MS 300

// ── Cached match data (written by poll_task, read by render functions) ────────
// We protect with the LVGL lock since renders happen inside it.
typedef struct {
    // game_state: "in", "post", "pre", "none"
    char game_state[8];

    // current match (live / post)
    char home_abbr[16];
    char away_abbr[16];
    char home_full[64];
    char away_full[64];
    char home_score[8];
    char away_score[8];
    char match_clock[16];

    // next match (pre / none)
    char opp_abbr[16];
    char opp_full[64];
    char date_str[16];   // YYYY-MM-DD
    char time_str[16];   // HH:MMZ
} match_data_t;

static match_data_t s_match = {0};

// ── UI widget handles ─────────────────────────────────────────────────────────

// ── MODE_COMPACT widgets ──────────────────────────────────────────────────────
static lv_obj_t *ui_logo_home;
static lv_obj_t *ui_logo_away;
static lv_obj_t *ui_logo_home_label;
static lv_obj_t *ui_logo_away_label;
static lv_obj_t *ui_center_main;
static lv_obj_t *ui_center_sub;
static lv_obj_t *ui_abbr_home;
static lv_obj_t *ui_abbr_away;

// ── MODE_SCOREBOARD widgets ───────────────────────────────────────────────────
// Line 1: home name (left) + score (center) + local time (right)
// Line 2: away name (left) + match clock (right)
static lv_obj_t *ui_sb_line1_home;
static lv_obj_t *ui_sb_line1_score;
static lv_obj_t *ui_sb_line1_time;
static lv_obj_t *ui_sb_line2_away;
static lv_obj_t *ui_sb_line2_clock;

// ── Month name helper ─────────────────────────────────────────────────────────
static const char *month_name(int m)
{
    static const char *names[] = {
        "January","February","March","April","May","June",
        "July","August","September","October","November","December"
    };
    if (m < 1 || m > 12) return "?";
    return names[m - 1];
}

// ── Format "YYYY-MM-DD" → "Month D, YYYY" ────────────────────────────────────
static void format_date(const char *iso, char *out, size_t out_len)
{
    int y = 0, mo = 0, d = 0;
    if (sscanf(iso, "%d-%d-%d", &y, &mo, &d) == 3) {
        snprintf(out, out_len, "%s %d, %d", month_name(mo), d, y);
    } else {
        snprintf(out, out_len, "%s", iso);
    }
}

// ── Get local time string "HH:MM" ─────────────────────────────────────────────
static void get_local_time_str(char *out, size_t out_len)
{
    time_t now = time(NULL);
    struct tm timeinfo;
    localtime_r(&now, &timeinfo);
    // Only show time if SNTP has synced (year > 2020)
    if (timeinfo.tm_year > 120) {
        strftime(out, out_len, "%H:%M", &timeinfo);
    } else {
        snprintf(out, out_len, "--:--");
    }
}

// ── build_ui ──────────────────────────────────────────────────────────────────
// Creates all LVGL widgets for both modes. Visibility is toggled by show_mode().
static void build_ui(void)
{
    lv_obj_t *scr = lv_screen_active();

    // Red background
    lv_obj_set_style_bg_color(scr, lv_color_hex(0xFF0000), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);

    // ── MODE_COMPACT widgets ──────────────────────────────────────────────────

    // Home logo box — top-left
    ui_logo_home = lv_obj_create(scr);
    lv_obj_set_size(ui_logo_home, 50, 40);
    lv_obj_align(ui_logo_home, LV_ALIGN_TOP_LEFT, 8, 4);
    lv_obj_set_style_bg_color(ui_logo_home, lv_color_hex(0x1a1a2e), 0);
    lv_obj_set_style_border_color(ui_logo_home, lv_color_hex(0x444444), 0);
    lv_obj_set_style_border_width(ui_logo_home, 1, 0);
    lv_obj_set_style_radius(ui_logo_home, 4, 0);
    lv_obj_set_style_pad_all(ui_logo_home, 0, 0);

    ui_logo_home_label = lv_label_create(ui_logo_home);
    lv_label_set_text(ui_logo_home_label, "---");
    lv_obj_set_style_text_color(ui_logo_home_label, lv_color_hex(0xaaaaaa), 0);
    lv_obj_center(ui_logo_home_label);

    // Away logo box — top-right
    ui_logo_away = lv_obj_create(scr);
    lv_obj_set_size(ui_logo_away, 50, 40);
    lv_obj_align(ui_logo_away, LV_ALIGN_TOP_RIGHT, -8, 4);
    lv_obj_set_style_bg_color(ui_logo_away, lv_color_hex(0x1a1a2e), 0);
    lv_obj_set_style_border_color(ui_logo_away, lv_color_hex(0x444444), 0);
    lv_obj_set_style_border_width(ui_logo_away, 1, 0);
    lv_obj_set_style_radius(ui_logo_away, 4, 0);
    lv_obj_set_style_pad_all(ui_logo_away, 0, 0);

    ui_logo_away_label = lv_label_create(ui_logo_away);
    lv_label_set_text(ui_logo_away_label, "---");
    lv_obj_set_style_text_color(ui_logo_away_label, lv_color_hex(0xaaaaaa), 0);
    lv_obj_center(ui_logo_away_label);

    // Center main label (score or date)
    ui_center_main = lv_label_create(scr);
    lv_label_set_text(ui_center_main, "");
    lv_obj_set_style_text_color(ui_center_main, lv_color_hex(0xffffff), 0);
    lv_obj_align(ui_center_main, LV_ALIGN_CENTER, 0, -8);

    // Center sub label (clock or kickoff time)
    ui_center_sub = lv_label_create(scr);
    lv_label_set_text(ui_center_sub, "");
    lv_obj_set_style_text_color(ui_center_sub, lv_color_hex(0xaaaaaa), 0);
    lv_obj_align(ui_center_sub, LV_ALIGN_CENTER, 0, 12);

    // Bottom abbreviation labels
    ui_abbr_home = lv_label_create(scr);
    lv_label_set_text(ui_abbr_home, "");
    lv_obj_set_style_text_color(ui_abbr_home, lv_color_hex(0xffffff), 0);
    lv_obj_align(ui_abbr_home, LV_ALIGN_BOTTOM_LEFT, 8, -4);

    ui_abbr_away = lv_label_create(scr);
    lv_label_set_text(ui_abbr_away, "");
    lv_obj_set_style_text_color(ui_abbr_away, lv_color_hex(0xffffff), 0);
    lv_obj_align(ui_abbr_away, LV_ALIGN_BOTTOM_RIGHT, -8, -4);

    // ── MODE_SCOREBOARD widgets ───────────────────────────────────────────────
    // Screen is 240×135. Two rows, each ~55px tall, centered vertically.
    // Row 1  (y ≈ 28): [home_full left] [score center] [local_time right]
    // Row 2  (y ≈ 82): [away_full left]                [match_clock right]

    // Line 1 — home team full name
    ui_sb_line1_home = lv_label_create(scr);
    lv_label_set_text(ui_sb_line1_home, "");
    lv_obj_set_style_text_color(ui_sb_line1_home, lv_color_hex(0xffffff), 0);
    lv_label_set_long_mode(ui_sb_line1_home, LV_LABEL_LONG_CLIP);
    lv_obj_set_width(ui_sb_line1_home, 100);
    lv_obj_align(ui_sb_line1_home, LV_ALIGN_TOP_LEFT, 6, 28);

    // Line 1 — score (center)
    ui_sb_line1_score = lv_label_create(scr);
    lv_label_set_text(ui_sb_line1_score, "");
    lv_obj_set_style_text_color(ui_sb_line1_score, lv_color_hex(0xffffff), 0);
    lv_obj_align(ui_sb_line1_score, LV_ALIGN_TOP_MID, 0, 28);

    // Line 1 — local time (right)
    ui_sb_line1_time = lv_label_create(scr);
    lv_label_set_text(ui_sb_line1_time, "");
    lv_obj_set_style_text_color(ui_sb_line1_time, lv_color_hex(0xdddddd), 0);
    lv_obj_align(ui_sb_line1_time, LV_ALIGN_TOP_RIGHT, -6, 28);

    // Line 2 — away team full name
    ui_sb_line2_away = lv_label_create(scr);
    lv_label_set_text(ui_sb_line2_away, "");
    lv_obj_set_style_text_color(ui_sb_line2_away, lv_color_hex(0xffffff), 0);
    lv_label_set_long_mode(ui_sb_line2_away, LV_LABEL_LONG_CLIP);
    lv_obj_set_width(ui_sb_line2_away, 140);
    lv_obj_align(ui_sb_line2_away, LV_ALIGN_TOP_LEFT, 6, 78);

    // Line 2 — match clock (right)
    ui_sb_line2_clock = lv_label_create(scr);
    lv_label_set_text(ui_sb_line2_clock, "");
    lv_obj_set_style_text_color(ui_sb_line2_clock, lv_color_hex(0xaaaaaa), 0);
    lv_obj_align(ui_sb_line2_clock, LV_ALIGN_TOP_RIGHT, -6, 78);

    // Start with MODE_COMPACT visible; hide scoreboard widgets
    lv_obj_add_flag(ui_sb_line1_home,  LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(ui_sb_line1_score, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(ui_sb_line1_time,  LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(ui_sb_line2_away,  LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(ui_sb_line2_clock, LV_OBJ_FLAG_HIDDEN);
}

// ── show_mode: toggle widget visibility based on current mode ─────────────────
// Must be called with the LVGL lock held.
static void show_mode(display_mode_t mode)
{
    bool compact    = (mode == MODE_COMPACT);
    bool scoreboard = (mode == MODE_SCOREBOARD);

    // Compact widgets
    if (compact) {
        lv_obj_clear_flag(ui_logo_home,  LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(ui_logo_away,  LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(ui_center_main, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(ui_center_sub,  LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(ui_abbr_home,   LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(ui_abbr_away,   LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(ui_logo_home,  LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(ui_logo_away,  LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(ui_center_main, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(ui_center_sub,  LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(ui_abbr_home,   LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(ui_abbr_away,   LV_OBJ_FLAG_HIDDEN);
    }

    // Scoreboard widgets
    if (scoreboard) {
        lv_obj_clear_flag(ui_sb_line1_home,  LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(ui_sb_line1_score, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(ui_sb_line1_time,  LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(ui_sb_line2_away,  LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(ui_sb_line2_clock, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(ui_sb_line1_home,  LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(ui_sb_line1_score, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(ui_sb_line1_time,  LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(ui_sb_line2_away,  LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(ui_sb_line2_clock, LV_OBJ_FLAG_HIDDEN);
    }
}

// ── render_compact: populate MODE_COMPACT widgets from s_match ────────────────
// Must be called with the LVGL lock held.
static void render_compact(void)
{
    const char *state = s_match.game_state;

    if (strcmp(state, "in") == 0 || strcmp(state, "post") == 0) {
        lv_label_set_text(ui_logo_home_label, s_match.home_abbr);
        lv_label_set_text(ui_logo_away_label, s_match.away_abbr);

        char score_buf[32];
        snprintf(score_buf, sizeof(score_buf), "%s  \xe2\x80\x94  %s",
                 s_match.home_score, s_match.away_score);
        lv_label_set_text(ui_center_main, score_buf);

        if (strcmp(state, "post") == 0 && strlen(s_match.match_clock) == 0) {
            lv_label_set_text(ui_center_sub, "FT");
        } else {
            lv_label_set_text(ui_center_sub, s_match.match_clock);
        }

        lv_label_set_text(ui_abbr_home, s_match.home_abbr);
        lv_label_set_text(ui_abbr_away, s_match.away_abbr);

    } else {
        // pre / none — show next match
        lv_label_set_text(ui_logo_home_label, "---");
        lv_label_set_text(ui_logo_away_label, s_match.opp_abbr[0] ? s_match.opp_abbr : "---");

        char date_buf[32] = "";
        if (s_match.date_str[0]) {
            format_date(s_match.date_str, date_buf, sizeof(date_buf));
        }
        lv_label_set_text(ui_center_main, date_buf);
        lv_label_set_text(ui_center_sub,  s_match.time_str);

        lv_label_set_text(ui_abbr_home, "---");
        lv_label_set_text(ui_abbr_away, s_match.opp_abbr[0] ? s_match.opp_abbr : "---");
    }
}

// ── render_scoreboard: populate MODE_SCOREBOARD widgets from s_match ──────────
// Must be called with the LVGL lock held.
static void render_scoreboard(void)
{
    const char *state = s_match.game_state;

    // Local time for line 1 right
    char time_buf[8];
    get_local_time_str(time_buf, sizeof(time_buf));
    lv_label_set_text(ui_sb_line1_time, time_buf);

    if (strcmp(state, "in") == 0 || strcmp(state, "post") == 0) {
        // Use full names; fall back to abbreviation if full name is empty
        const char *home = s_match.home_full[0] ? s_match.home_full : s_match.home_abbr;
        const char *away = s_match.away_full[0] ? s_match.away_full : s_match.away_abbr;

        lv_label_set_text(ui_sb_line1_home, home);

        char score_buf[16];
        snprintf(score_buf, sizeof(score_buf), "%s-%s",
                 s_match.home_score, s_match.away_score);
        lv_label_set_text(ui_sb_line1_score, score_buf);

        lv_label_set_text(ui_sb_line2_away, away);

        if (strcmp(state, "post") == 0 && strlen(s_match.match_clock) == 0) {
            lv_label_set_text(ui_sb_line2_clock, "FT");
        } else {
            lv_label_set_text(ui_sb_line2_clock, s_match.match_clock);
        }

    } else {
        // pre / none — show next match info in the two lines
        const char *opp = s_match.opp_full[0] ? s_match.opp_full : s_match.opp_abbr;

        lv_label_set_text(ui_sb_line1_home, "Next match:");

        char date_buf[32] = "";
        if (s_match.date_str[0]) {
            format_date(s_match.date_str, date_buf, sizeof(date_buf));
        }
        lv_label_set_text(ui_sb_line1_score, date_buf);

        lv_label_set_text(ui_sb_line2_away, opp[0] ? opp : "---");
        lv_label_set_text(ui_sb_line2_clock, s_match.time_str);
    }
}

// ── update_ui: parse JSON into s_match and render current mode ────────────────
// Must be called with the LVGL lock held.
static void update_ui(cJSON *root)
{
    cJSON *gs = cJSON_GetObjectItem(root, "game_state");
    if (!cJSON_IsString(gs)) return;

    strncpy(s_match.game_state, gs->valuestring, sizeof(s_match.game_state) - 1);
    s_match.game_state[sizeof(s_match.game_state) - 1] = '\0';

    const char *state = s_match.game_state;

    if (strcmp(state, "in") == 0 || strcmp(state, "post") == 0) {
        cJSON *cm    = cJSON_GetObjectItem(root, "current_match");
        cJSON *home  = cJSON_GetObjectItem(cm, "home_team");
        cJSON *away  = cJSON_GetObjectItem(cm, "away_team");
        cJSON *hfull = cJSON_GetObjectItem(cm, "home_team_full");
        cJSON *afull = cJSON_GetObjectItem(cm, "away_team_full");
        cJSON *hs    = cJSON_GetObjectItem(cm, "home_score");
        cJSON *as_   = cJSON_GetObjectItem(cm, "away_score");
        cJSON *clock = cJSON_GetObjectItem(cm, "match_clock");

        strncpy(s_match.home_abbr,  cJSON_IsString(home)  ? home->valuestring  : "---", sizeof(s_match.home_abbr)  - 1);
        strncpy(s_match.away_abbr,  cJSON_IsString(away)  ? away->valuestring  : "---", sizeof(s_match.away_abbr)  - 1);
        strncpy(s_match.home_full,  cJSON_IsString(hfull) ? hfull->valuestring : "",    sizeof(s_match.home_full)  - 1);
        strncpy(s_match.away_full,  cJSON_IsString(afull) ? afull->valuestring : "",    sizeof(s_match.away_full)  - 1);
        strncpy(s_match.home_score, cJSON_IsString(hs)    ? hs->valuestring    : "-",   sizeof(s_match.home_score) - 1);
        strncpy(s_match.away_score, cJSON_IsString(as_)   ? as_->valuestring   : "-",   sizeof(s_match.away_score) - 1);
        strncpy(s_match.match_clock,cJSON_IsString(clock) ? clock->valuestring : "",    sizeof(s_match.match_clock)- 1);

        // Null-terminate all
        s_match.home_abbr[sizeof(s_match.home_abbr) - 1]   = '\0';
        s_match.away_abbr[sizeof(s_match.away_abbr) - 1]   = '\0';
        s_match.home_full[sizeof(s_match.home_full) - 1]   = '\0';
        s_match.away_full[sizeof(s_match.away_full) - 1]   = '\0';
        s_match.home_score[sizeof(s_match.home_score) - 1] = '\0';
        s_match.away_score[sizeof(s_match.away_score) - 1] = '\0';
        s_match.match_clock[sizeof(s_match.match_clock) - 1] = '\0';

    } else {
        cJSON *nm   = cJSON_GetObjectItem(root, "next_match");
        cJSON *opp  = cJSON_GetObjectItem(nm, "opponent");
        cJSON *ofull= cJSON_GetObjectItem(nm, "opponent_full");
        cJSON *date = cJSON_GetObjectItem(nm, "date");
        cJSON *t    = cJSON_GetObjectItem(nm, "time");

        strncpy(s_match.opp_abbr, cJSON_IsString(opp)   ? opp->valuestring   : "---", sizeof(s_match.opp_abbr) - 1);
        strncpy(s_match.opp_full, cJSON_IsString(ofull)  ? ofull->valuestring : "",    sizeof(s_match.opp_full) - 1);
        strncpy(s_match.date_str, cJSON_IsString(date)   ? date->valuestring  : "",    sizeof(s_match.date_str) - 1);
        strncpy(s_match.time_str, cJSON_IsString(t)      ? t->valuestring     : "",    sizeof(s_match.time_str) - 1);

        s_match.opp_abbr[sizeof(s_match.opp_abbr) - 1] = '\0';
        s_match.opp_full[sizeof(s_match.opp_full) - 1] = '\0';
        s_match.date_str[sizeof(s_match.date_str) - 1] = '\0';
        s_match.time_str[sizeof(s_match.time_str) - 1] = '\0';
    }

    // Render to the current mode
    display_mode_t mode = s_display_mode;
    show_mode(mode);
    if (mode == MODE_COMPACT) {
        render_compact();
    } else {
        render_scoreboard();
    }
}

// ── Button ISR ────────────────────────────────────────────────────────────────
static void IRAM_ATTR btn_isr_handler(void *arg)
{
    int64_t now_ms = esp_timer_get_time() / 1000;
    if ((now_ms - s_last_btn_ms) < BTN_DEBOUNCE_MS) {
        return; // debounce
    }
    s_last_btn_ms = now_ms;

    // Cycle through modes
    display_mode_t next = (display_mode_t)((s_display_mode + 1) % MODE_COUNT);
    s_display_mode = next;
}

// ── Button init ───────────────────────────────────────────────────────────────
static void btn_init(void)
{
    gpio_config_t io_conf = {
        .pin_bit_mask = BIT64(BTN_GPIO),
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_NEGEDGE,  // active-low button
    };
    gpio_config(&io_conf);
    gpio_install_isr_service(0);
    gpio_isr_handler_add(BTN_GPIO, btn_isr_handler, NULL);
    ESP_LOGI(TAG, "Button ISR registered on GPIO%d", BTN_GPIO);
}

// ── WiFi event handler ────────────────────────────────────────────────────────
static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                                int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        if (s_retry_num < WIFI_MAX_RETRY) {
            esp_wifi_connect();
            s_retry_num++;
            ESP_LOGW(TAG, "WiFi disconnected, retrying (%d/%d)...", s_retry_num, WIFI_MAX_RETRY);
        } else {
            xEventGroupSetBits(s_wifi_event_group, WIFI_FAIL_BIT);
            ESP_LOGE(TAG, "WiFi connection failed after %d retries", WIFI_MAX_RETRY);
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        ESP_LOGI(TAG, "WiFi connected, IP: " IPSTR, IP2STR(&event->ip_info.ip));
        s_retry_num = 0;
        xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
    }
}

// ── WiFi init ─────────────────────────────────────────────────────────────────
static bool wifi_init_sta(void)
{
    s_wifi_event_group = xEventGroupCreate();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    esp_event_handler_instance_t instance_any_id;
    esp_event_handler_instance_t instance_got_ip;
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, &instance_any_id));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, &instance_got_ip));

    wifi_config_t wifi_config = {
        .sta = {
            .ssid     = WIFI_SSID,
            .password = WIFI_PASS,
            // WPA2_PSK covers personal hotspots and GTother.
            // WIFI_AUTH_OPEN as a fallback is handled automatically by the driver
            // when password is empty; setting WPA2_PSK here means open networks
            // with no password must use an empty WIFI_PASS string.
            .threshold.authmode = WIFI_AUTH_WPA2_PSK,
            .pmf_cfg = {
                .capable  = true,
                .required = false,
            },
        },
    };

    // If no password is configured, allow open networks too
    if (strlen(WIFI_PASS) == 0) {
        wifi_config.sta.threshold.authmode = WIFI_AUTH_OPEN;
    }

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "Connecting to SSID: %s", WIFI_SSID);

    EventBits_t bits = xEventGroupWaitBits(s_wifi_event_group,
        WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
        pdFALSE, pdFALSE, portMAX_DELAY);

    return (bits & WIFI_CONNECTED_BIT) != 0;
}

// ── SNTP init ─────────────────────────────────────────────────────────────────
static void sntp_init_time(void)
{
    ESP_LOGI(TAG, "Initializing SNTP...");
    esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "pool.ntp.org");
    esp_sntp_init();

    // Set timezone — Eastern Time (US) with DST rules
    setenv("TZ", "EST5EDT,M3.2.0,M11.1.0", 1);
    tzset();

    // Wait up to 10s for SNTP sync
    int retry = 0;
    const int max_retry = 20;
    while (sntp_get_sync_status() == SNTP_SYNC_STATUS_RESET && retry < max_retry) {
        ESP_LOGI(TAG, "Waiting for SNTP sync... (%d/%d)", retry + 1, max_retry);
        vTaskDelay(pdMS_TO_TICKS(500));
        retry++;
    }

    if (sntp_get_sync_status() == SNTP_SYNC_STATUS_COMPLETED) {
        time_t now;
        struct tm timeinfo;
        time(&now);
        localtime_r(&now, &timeinfo);
        char buf[32];
        strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S %Z", &timeinfo);
        ESP_LOGI(TAG, "SNTP synced: %s", buf);
    } else {
        ESP_LOGW(TAG, "SNTP sync timed out — time will show --:--");
    }
}

// ── HTTP response buffer ──────────────────────────────────────────────────────
#define HTTP_BUF_SIZE 2048

typedef struct {
    char buf[HTTP_BUF_SIZE];
    int  len;
} http_buf_t;

static esp_err_t http_event_handler(esp_http_client_event_t *evt)
{
    http_buf_t *resp = (http_buf_t *)evt->user_data;
    if (evt->event_id == HTTP_EVENT_ON_DATA) {
        int copy_len = evt->data_len;
        if (resp->len + copy_len >= HTTP_BUF_SIZE - 1) {
            copy_len = HTTP_BUF_SIZE - 1 - resp->len;
        }
        memcpy(resp->buf + resp->len, evt->data, copy_len);
        resp->len += copy_len;
        resp->buf[resp->len] = '\0';
    }
    return ESP_OK;
}

// ── Mode check task: watches for button press and re-renders ──────────────────
// Runs every 100ms. When s_display_mode has changed, re-renders the display.
static void mode_task(void *pvParameters)
{
    display_mode_t last_mode = s_display_mode;
    while (1) {
        display_mode_t current = s_display_mode;
        if (current != last_mode) {
            last_mode = current;
            ESP_LOGI(TAG, "Display mode -> %s",
                     current == MODE_COMPACT ? "COMPACT" : "SCOREBOARD");
            lvgl_port_lock(0);
            show_mode(current);
            if (current == MODE_COMPACT) {
                render_compact();
            } else {
                render_scoreboard();
            }
            lvgl_port_unlock();
        }
        // Scoreboard mode: refresh local time every 30s
        if (current == MODE_SCOREBOARD) {
            static uint32_t sb_tick = 0;
            sb_tick++;
            if (sb_tick >= 300) {  // 300 * 100ms = 30s
                sb_tick = 0;
                lvgl_port_lock(0);
                render_scoreboard();
                lvgl_port_unlock();
            }
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

// ── Poll task ─────────────────────────────────────────────────────────────────
static void poll_task(void *pvParameters)
{
    static http_buf_t resp;

    while (1) {
        resp.len = 0;
        memset(resp.buf, 0, sizeof(resp.buf));

        esp_http_client_config_t config = {
            .url           = LAMBDA_URL,
            .event_handler = http_event_handler,
            .user_data     = &resp,
            .timeout_ms    = 10000,
        };

        esp_http_client_handle_t client = esp_http_client_init(&config);
        esp_err_t err = esp_http_client_perform(client);

        int sleep_seconds = 60;

        if (err == ESP_OK) {
            int status = esp_http_client_get_status_code(client);
            ESP_LOGI(TAG, "HTTP %d, %d bytes", status, resp.len);
            ESP_LOGI(TAG, "Response: %s", resp.buf);

            cJSON *root = cJSON_Parse(resp.buf);
            if (root) {
                cJSON *gs = cJSON_GetObjectItem(root, "game_state");
                cJSON *ss = cJSON_GetObjectItem(root, "sleep_seconds");

                if (cJSON_IsString(gs)) {
                    ESP_LOGI(TAG, "game_state: %s", gs->valuestring);
                }
                if (cJSON_IsNumber(ss)) {
                    sleep_seconds = ss->valueint;
                    ESP_LOGI(TAG, "next poll in %d seconds", sleep_seconds);
                }

                // Log match details
                cJSON *cm = cJSON_GetObjectItem(root, "current_match");
                if (cJSON_IsObject(cm)) {
                    cJSON *home  = cJSON_GetObjectItem(cm, "home_team");
                    cJSON *hfull = cJSON_GetObjectItem(cm, "home_team_full");
                    cJSON *away  = cJSON_GetObjectItem(cm, "away_team");
                    cJSON *afull = cJSON_GetObjectItem(cm, "away_team_full");
                    cJSON *hs    = cJSON_GetObjectItem(cm, "home_score");
                    cJSON *as_   = cJSON_GetObjectItem(cm, "away_score");
                    cJSON *clock = cJSON_GetObjectItem(cm, "match_clock");
                    ESP_LOGI(TAG, "Match: %s (%s) %s - %s %s (%s) [%s]",
                        cJSON_IsString(home)  ? home->valuestring  : "?",
                        cJSON_IsString(hfull) ? hfull->valuestring : "?",
                        cJSON_IsString(hs)    ? hs->valuestring    : "?",
                        cJSON_IsString(as_)   ? as_->valuestring   : "?",
                        cJSON_IsString(away)  ? away->valuestring  : "?",
                        cJSON_IsString(afull) ? afull->valuestring : "?",
                        cJSON_IsString(clock) ? clock->valuestring : "?");
                }

                cJSON *nm = cJSON_GetObjectItem(root, "next_match");
                if (cJSON_IsObject(nm)) {
                    cJSON *opp   = cJSON_GetObjectItem(nm, "opponent");
                    cJSON *ofull = cJSON_GetObjectItem(nm, "opponent_full");
                    cJSON *date  = cJSON_GetObjectItem(nm, "date");
                    cJSON *t     = cJSON_GetObjectItem(nm, "time");
                    ESP_LOGI(TAG, "Next match vs %s (%s) on %s at %s",
                        cJSON_IsString(opp)   ? opp->valuestring   : "?",
                        cJSON_IsString(ofull) ? ofull->valuestring : "?",
                        cJSON_IsString(date)  ? date->valuestring  : "?",
                        cJSON_IsString(t)     ? t->valuestring     : "?");
                }

                lvgl_port_lock(0);
                update_ui(root);
                lvgl_port_unlock();

                cJSON_Delete(root);
            } else {
                ESP_LOGE(TAG, "JSON parse failed");
            }
        } else {
            ESP_LOGE(TAG, "HTTP request failed: %s", esp_err_to_name(err));
        }

        esp_http_client_cleanup(client);

        ESP_LOGI(TAG, "Sleeping %d seconds until next poll", sleep_seconds);
        vTaskDelay(pdMS_TO_TICKS((uint32_t)sleep_seconds * 1000));
    }
}

// ── app_main ──────────────────────────────────────────────────────────────────
void app_main(void)
{
    // 1. NVS (required by WiFi)
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    // 2. Power up the display
    gpio_config_t pwr_cfg = {.pin_bit_mask = BIT64(PIN_NUM_PWR), .mode = GPIO_MODE_OUTPUT};
    gpio_config(&pwr_cfg);
    gpio_set_level(PIN_NUM_PWR, 1);

    // 3. Turn on backlight
    gpio_config_t bk_cfg = {.pin_bit_mask = BIT64(PIN_NUM_BKLT), .mode = GPIO_MODE_OUTPUT};
    gpio_config(&bk_cfg);
    gpio_set_level(PIN_NUM_BKLT, 1);

    // 4. SPI bus
    spi_bus_config_t buscfg = {
        .sclk_io_num     = PIN_NUM_SCK,
        .mosi_io_num     = PIN_NUM_MOSI,
        .miso_io_num     = -1,
        .quadwp_io_num   = -1,
        .quadhd_io_num   = -1,
        .max_transfer_sz = 240 * 135 * sizeof(uint16_t),
    };
    ESP_ERROR_CHECK(spi_bus_initialize(LCD_HOST, &buscfg, SPI_DMA_CH_AUTO));

    // 5. Panel IO
    esp_lcd_panel_io_handle_t io_handle = NULL;
    esp_lcd_panel_io_spi_config_t io_config = {
        .dc_gpio_num       = PIN_NUM_DC,
        .cs_gpio_num       = PIN_NUM_CS,
        .pclk_hz           = 40 * 1000 * 1000,
        .lcd_cmd_bits      = 8,
        .lcd_param_bits    = 8,
        .spi_mode          = 0,
        .trans_queue_depth = 10,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)LCD_HOST, &io_config, &io_handle));

    // 6. ST7789 panel driver
    esp_lcd_panel_handle_t panel_handle = NULL;
    esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num = PIN_NUM_RST,
        .rgb_ele_order  = LCD_RGB_ELEMENT_ORDER_BGR,
        .bits_per_pixel = 16,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(io_handle, &panel_config, &panel_handle));
    esp_lcd_panel_reset(panel_handle);
    esp_lcd_panel_init(panel_handle);
    esp_lcd_panel_set_gap(panel_handle, 40, 52);
    esp_lcd_panel_invert_color(panel_handle, true);
    esp_lcd_panel_disp_on_off(panel_handle, true);

    // 7. LVGL port
    const lvgl_port_cfg_t lvgl_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    ESP_ERROR_CHECK(lvgl_port_init(&lvgl_cfg));

    const lvgl_port_display_cfg_t disp_cfg = {
        .io_handle      = io_handle,
        .panel_handle   = panel_handle,
        .control_handle = NULL,
        .buffer_size    = 240 * 135,
        .double_buffer  = true,
        .trans_size     = 0,
        .hres           = 240,
        .vres           = 135,
        .rotation       = { .swap_xy = true, .mirror_x = false, .mirror_y = true },
        .color_format   = LV_COLOR_FORMAT_RGB565,
    };
    lv_display_t *disp = lvgl_port_add_disp(&disp_cfg);
    (void)disp;

    // 8. Build the scoreboard UI
    lvgl_port_lock(0);
    build_ui();
    lvgl_port_unlock();

    // 9. Button
    btn_init();

    // 10. Connect to WiFi
    bool connected = wifi_init_sta();
    if (!connected) {
        ESP_LOGE(TAG, "WiFi failed — poll task will not start");
        lvgl_port_lock(0);
        lv_label_set_text(ui_center_main, "WiFi Failed");
        lv_label_set_text(ui_center_sub,  "Check config");
        lvgl_port_unlock();
        while (1) { vTaskDelay(pdMS_TO_TICKS(1000)); }
    }

    // 11. SNTP time sync
    sntp_init_time();

    // 12. Start tasks
    xTaskCreate(poll_task, "poll_task",  8192, NULL, 5, NULL);
    xTaskCreate(mode_task, "mode_task",  2048, NULL, 4, NULL);

    // Keep app_main alive
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
