#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lvgl_port.h"
#include "esp_log.h"
#include "esp_http_client.h"
#include "esp_sntp.h"
#include "nvs_flash.h"
#include "cJSON.h"
#include "lvgl.h"
#include "sdkconfig.h"
#include "wifi_manager.h"
#include "network_diagnostic.h"
#include "football_ui.h"
#include "espn_client.h"
#include "esp_timer.h"
#include <stdlib.h>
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
#define LCD_DRAW_LINES 20

// Legacy polling is disabled in the default Wi-Fi diagnostic build.
#define LAMBDA_URL CONFIG_FOOTBALL_LAMBDA_URL
// Built-in D2 wiring on the Adafruit ESP32-S3 Reverse TFT Feather.
#define BTN_GPIO 2
static const char *TAG = "esp-football";

#if !CONFIG_FOOTBALL_WIFI_DIAGNOSTIC
// ── Display mode ──────────────────────────────────────────────────────────────
typedef enum {
    MODE_COMPACT    = 0,   // logo boxes + score + abbr (original layout)
    MODE_SCOREBOARD = 1,   // 2-line text: home name|score|time / away name|match clock
    MODE_COUNT      = 2,
} display_mode_t;

static volatile display_mode_t s_display_mode = MODE_COMPACT;

#endif

#define BTN_DEBOUNCE_MS 40

#if CONFIG_FOOTBALL_WIFI_DIAGNOSTIC
static unsigned s_button_presses;
#if CONFIG_FOOTBALL_DIAGNOSTIC_SCREEN
static lv_obj_t *ui_diag_status;
static lv_obj_t *ui_diag_detail;
static lv_obj_t *ui_diag_button;
#endif
#endif

#if !CONFIG_FOOTBALL_WIFI_DIAGNOSTIC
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

#endif

// ── build_ui ──────────────────────────────────────────────────────────────────
// Creates all LVGL widgets for both modes. Visibility is toggled by show_mode().
static void build_ui(void)
{
    lv_obj_t *scr = lv_screen_active();

    // Red background
    lv_obj_set_style_bg_color(scr, lv_color_hex(0xFF0000), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);

#if CONFIG_FOOTBALL_WIFI_DIAGNOSTIC
#if CONFIG_FOOTBALL_DIAGNOSTIC_SCREEN
    lv_obj_t *title = lv_label_create(scr);
    lv_label_set_text(title, "WI-FI / ESPN TEST");
    lv_obj_set_style_text_color(title, lv_color_hex(0xffffff), 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 8);

    ui_diag_status = lv_label_create(scr);
    lv_label_set_text(ui_diag_status, "Starting...");
    lv_obj_set_style_text_color(ui_diag_status, lv_color_hex(0xffffff), 0);
    lv_obj_align(ui_diag_status, LV_ALIGN_TOP_MID, 0, 36);

    ui_diag_detail = lv_label_create(scr);
    lv_obj_set_width(ui_diag_detail, 228);
    lv_obj_set_style_text_align(ui_diag_detail, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(ui_diag_detail, lv_color_hex(0xffffff), 0);
    lv_label_set_text(ui_diag_detail, "Waiting for configuration");
    lv_obj_align(ui_diag_detail, LV_ALIGN_TOP_MID, 0, 60);

    ui_diag_button = lv_label_create(scr);
    lv_obj_set_style_text_color(ui_diag_button, lv_color_hex(0xffffff), 0);
    lv_label_set_text(ui_diag_button, "D2 presses: 0");
    lv_obj_align(ui_diag_button, LV_ALIGN_BOTTOM_MID, 0, -8);
#else
    football_ui_create(scr);
#endif
#else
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
#endif
}

#if !CONFIG_FOOTBALL_WIFI_DIAGNOSTIC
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

#endif

// Built-in D2 is active HIGH. Poll/debounce in mode_task, never touch LVGL in an ISR.
static void btn_init(void)
{
    const gpio_config_t config = {
        .pin_bit_mask = BIT64(BTN_GPIO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&config));
    ESP_LOGI(TAG, "D2 input on GPIO%d (active HIGH)", BTN_GPIO);
}

#if CONFIG_FOOTBALL_WIFI_DIAGNOSTIC && CONFIG_FOOTBALL_DIAGNOSTIC_SCREEN
// Called only by the UI/input task, with the LVGL lock held.
static void render_wifi_diagnostic(void)
{
    football_wifi_status_t status = football_wifi_status();
    char detail[100];
    switch (status.phase) {
    case FOOTBALL_WIFI_NOT_CONFIGURED:
        lv_label_set_text(ui_diag_status, "Configure hotspot first");
        snprintf(detail, sizeof(detail), "Set SSID/password locally\nusing idf.py menuconfig");
        break;
    case FOOTBALL_WIFI_CONNECTED: {
        football_network_status_t network = football_network_diagnostic_status();
        lv_label_set_text(ui_diag_status, network.title);
        if (network.passed) {
            time_t now = time(NULL);
            struct tm local;
            localtime_r(&now, &local);
            char clock[40];
            strftime(clock, sizeof(clock), "%b %d %H:%M:%S %Z", &local);
            snprintf(detail, sizeof(detail), "IP: %s\n%s", status.ip, clock);
        } else {
            snprintf(detail, sizeof(detail), "%s", network.detail);
        }
        break;
    }
    case FOOTBALL_WIFI_RETRYING:
        lv_label_set_text(ui_diag_status, "Retrying...");
        snprintf(detail, sizeof(detail), "%s (%d)\nNext attempt in %lu s",
                 football_wifi_reason_name(status.disconnect_reason), status.disconnect_reason,
                 (unsigned long)status.retry_seconds);
        break;
    default:
        lv_label_set_text(ui_diag_status, "Connecting...");
        snprintf(detail, sizeof(detail), "Attempt %lu\nWaiting for hotspot / IP",
                 (unsigned long)status.attempts);
        break;
    }
    lv_label_set_text(ui_diag_detail, detail);
    lv_label_set_text_fmt(ui_diag_button, "D2 presses: %u", s_button_presses);
}
#endif

#if !CONFIG_FOOTBALL_WIFI_DIAGNOSTIC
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

#endif

// Input/UI starts before Wi-Fi and stays responsive throughout reconnects.
static void mode_task(void *pvParameters)
{
    int raw_last = gpio_get_level(BTN_GPIO);
    int stable = raw_last;
    int64_t changed_at = esp_timer_get_time() / 1000;
    int64_t last_render = 0;
#if !CONFIG_FOOTBALL_WIFI_DIAGNOSTIC
    display_mode_t last_mode = s_display_mode;
#endif
    for (;;) {
        int64_t now = esp_timer_get_time() / 1000;
        int raw = gpio_get_level(BTN_GPIO);
        if (raw != raw_last) {
            raw_last = raw;
            changed_at = now;
        }
        bool pressed = false;
        if (raw != stable && now - changed_at >= BTN_DEBOUNCE_MS) {
            stable = raw;
            pressed = stable == 1;
        }
        if (pressed) {
#if CONFIG_FOOTBALL_WIFI_DIAGNOSTIC
            ++s_button_presses;
#else
            s_display_mode = (display_mode_t)((s_display_mode + 1) % MODE_COUNT);
#endif
        }
        if (pressed || now - last_render >= 200) {
            last_render = now;
            lvgl_port_lock(0);
#if CONFIG_FOOTBALL_WIFI_DIAGNOSTIC
#if CONFIG_FOOTBALL_DIAGNOSTIC_SCREEN
            render_wifi_diagnostic();
#else
            if (pressed) ESP_LOGI(TAG, "Display mode: %s", football_ui_next_mode());
            football_matches_t matches = football_espn_snapshot();
            football_wifi_status_t wifi = football_wifi_status();
            football_network_status_t network = football_network_diagnostic_status();
            football_ui_render(&matches, &wifi, &network);
#endif
#else
            display_mode_t current = s_display_mode;
            if (current != last_mode) {
                last_mode = current;
                show_mode(current);
                if (current == MODE_COMPACT) render_compact();
                else render_scoreboard();
            } else if (current == MODE_SCOREBOARD) {
                render_scoreboard();
            }
#endif
            lvgl_port_unlock();
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

#if !CONFIG_FOOTBALL_WIFI_DIAGNOSTIC
// ── Poll task ─────────────────────────────────────────────────────────────────
static void poll_task(void *pvParameters)
{
    static http_buf_t resp;

    while (1) {
        if (!football_wifi_wait_connected(pdMS_TO_TICKS(1000))) continue;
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

#endif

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
        .max_transfer_sz = 240 * LCD_DRAW_LINES * sizeof(uint16_t),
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
        .rgb_ele_order  = LCD_RGB_ELEMENT_ORDER_RGB,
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
        // Render strips, as in ESP-IDF's SPI LCD example. Two full-screen
        // buffers consumed 129,600 bytes; leave room for TLS certificate checks.
        .buffer_size    = 240 * LCD_DRAW_LINES,
        .double_buffer  = true,
        .trans_size     = 0,
        .hres           = 240,
        .vres           = 135,
        .rotation       = { .swap_xy = true, .mirror_x = false, .mirror_y = true },
        .color_format   = LV_COLOR_FORMAT_RGB565,
        // ST7789 receives each RGB565 pixel most significant byte first.
        .flags.swap_bytes = true,
    };
    lv_display_t *disp = lvgl_port_add_disp(&disp_cfg);
    (void)disp;

    // 8. Build the scoreboard UI
    lvgl_port_lock(0);
    build_ui();
    lvgl_port_unlock();

    // 9. Button
    btn_init();

    // Start input/UI before connecting so offline startup remains usable.
    if (xTaskCreate(mode_task, "mode_task", 6144, NULL, 4, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Cannot start UI/input task");
        abort();
    }
    ESP_ERROR_CHECK(football_wifi_start());

#if CONFIG_FOOTBALL_WIFI_DIAGNOSTIC
    ESP_LOGI(TAG, "Network diagnostic: SNTP and verified ESPN HTTPS; Lambda disabled");
    ESP_ERROR_CHECK(football_network_diagnostic_start());
#else
    // Retain legacy behavior as an opt-in while direct ESPN support is developed.
    while (!football_wifi_wait_connected(pdMS_TO_TICKS(1000))) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    sntp_init_time();
    if (xTaskCreate(poll_task, "poll_task", 8192, NULL, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Cannot start legacy polling task");
        abort();
    }
#endif

    // Keep app_main alive
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
