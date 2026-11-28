#include "football_ui.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "logo_cache.h"

#define RED 0xEF1C24
#define WHITE 0xFFFFFF

LV_FONT_DECLARE(football_arial_narrow_bold_16);
LV_FONT_DECLARE(football_arial_narrow_bold_20);
LV_FONT_DECLARE(football_arial_narrow_bold_22);
LV_FONT_DECLARE(football_arial_narrow_bold_24);

typedef enum { ANFIELD, CLASSIC, UPCOMING, MODE_COUNT } football_view_t;
static football_view_t s_mode;
static const char *s_names[] = {"Anfield", "Classic", "Upcoming"};
static lv_obj_t *s_anfield, *s_matchup;
static lv_obj_t *s_names_labels[2], *s_scores[2], *s_wall_clock, *s_match_clock;
static lv_obj_t *s_logos[2], *s_logo_fallback[2], *s_abbreviations[2];
static lv_obj_t *s_date, *s_kickoff, *s_zone, *s_heading, *s_scoreline;
static lv_obj_t *s_empty, *s_footer;
static lv_obj_t *s_popup, *s_popup_label;
static lv_timer_t *s_popup_timer;

static lv_obj_t *label(lv_obj_t *parent, int x, int y, int width, const lv_font_t *font, lv_text_align_t align)
{
    lv_obj_t *object = lv_label_create(parent);
    lv_label_set_text(object, "");
    lv_obj_set_pos(object, x, y);
    lv_obj_set_width(object, width);
    lv_label_set_long_mode(object, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_color(object, lv_color_hex(WHITE), 0);
    lv_obj_set_style_text_font(object, font, 0);
    lv_obj_set_style_text_align(object, align, 0);
    return object;
}

static lv_obj_t *panel(lv_obj_t *parent, int x, int y, int width, int height, uint32_t color)
{
    lv_obj_t *object = lv_obj_create(parent);
    lv_obj_remove_style_all(object);
    lv_obj_set_pos(object, x, y);
    lv_obj_set_size(object, width, height);
    lv_obj_set_style_bg_color(object, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(object, LV_OPA_COVER, 0);
    lv_obj_remove_flag(object, LV_OBJ_FLAG_SCROLLABLE);
    return object;
}

static void visible(lv_obj_t *object, bool show)
{
    if (show) lv_obj_remove_flag(object, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(object, LV_OBJ_FLAG_HIDDEN);
}

static void text(lv_obj_t *object, const char *value)
{
    if (strcmp(lv_label_get_text(object), value)) lv_label_set_text(object, value);
}

static void fit(lv_obj_t *object, const char *value, int width, bool large)
{
    const lv_font_t *fonts[] = {&lv_font_montserrat_24, &lv_font_montserrat_20,
                               &lv_font_montserrat_16, &lv_font_montserrat_12};
    const lv_font_t *font = fonts[3];
    for (unsigned i = large ? 0 : 1; i < 4; ++i) {
        lv_point_t measured;
        lv_text_get_size(&measured, value, fonts[i], 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        if (measured.x <= width) {
            font = fonts[i];
            break;
        }
    }
    if (lv_obj_get_style_text_font(object, 0) != font) lv_obj_set_style_text_font(object, font, 0);
    text(object, value);
}

static void hide_popup(lv_timer_t *timer)
{
    visible(s_popup, false);
    lv_timer_pause(timer);
}

void football_ui_create(lv_obj_t *screen)
{
    s_mode = ANFIELD;
    lv_obj_set_style_bg_color(screen, lv_color_hex(RED), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    s_anfield = panel(screen, 0, 0, 240, 115, RED);
    for (unsigned row = 0; row < 2; ++row) {
        s_names_labels[row] = label(s_anfield, 10, 0, 127, &football_arial_narrow_bold_24, LV_TEXT_ALIGN_LEFT);
        s_scores[row] = label(s_anfield, 144, 0, 28, &football_arial_narrow_bold_24, LV_TEXT_ALIGN_CENTER);
    }
    s_wall_clock = label(s_anfield, 175, 0, 55, &football_arial_narrow_bold_24, LV_TEXT_ALIGN_RIGHT);
    s_match_clock = label(s_anfield, 172, 0, 58, &football_arial_narrow_bold_24, LV_TEXT_ALIGN_RIGHT);

    s_matchup = panel(screen, 0, 0, 240, 115, RED);
    s_heading = label(s_matchup, 68, 7, 104, &lv_font_montserrat_12, LV_TEXT_ALIGN_CENTER);
    for (unsigned side = 0; side < 2; ++side) {
        int x = side ? 173 : 3;
        // A white backing keeps red/black transparent crests legible on red.
        panel(s_matchup, x, 27, 64, 64, WHITE);
        s_logos[side] = lv_image_create(s_matchup);
        lv_obj_set_pos(s_logos[side], x, 27);
        visible(s_logos[side], false);
        s_logo_fallback[side] = label(s_matchup, x, 47, 64, &lv_font_montserrat_20, LV_TEXT_ALIGN_CENTER);
        lv_obj_set_style_text_color(s_logo_fallback[side], lv_color_hex(RED), 0);
        s_abbreviations[side] = label(s_matchup, x, 94, 64, &lv_font_montserrat_20, LV_TEXT_ALIGN_CENTER);
    }
    s_date = label(s_matchup, 68, 40, 104, &lv_font_montserrat_12, LV_TEXT_ALIGN_CENTER);
    s_kickoff = label(s_matchup, 68, 58, 104, &lv_font_montserrat_24, LV_TEXT_ALIGN_CENTER);
    s_zone = label(s_matchup, 68, 86, 104, &lv_font_montserrat_12, LV_TEXT_ALIGN_CENTER);
    s_scoreline = label(s_matchup, 68, 25, 104, &lv_font_montserrat_24, LV_TEXT_ALIGN_CENTER);

    s_empty = label(screen, 10, 51, 220, &lv_font_montserrat_16, LV_TEXT_ALIGN_CENTER);
    s_footer = label(screen, 10, 119, 220, &lv_font_montserrat_12, LV_TEXT_ALIGN_CENTER);
    lv_obj_set_style_text_opa(s_footer, LV_OPA_80, 0);

    // One hard-edged shadow color behind the white-bordered red card.
    s_popup = lv_obj_create(screen);
    lv_obj_remove_style_all(s_popup);
    lv_obj_set_size(s_popup, 138, 50);
    lv_obj_set_pos(s_popup, 51, 42);
    lv_obj_remove_flag(s_popup, LV_OBJ_FLAG_SCROLLABLE);
    panel(s_popup, 8, 8, 126, 38, 0x000000);
    lv_obj_t *card = panel(s_popup, 0, 0, 126, 38, RED);
    lv_obj_set_style_border_color(card, lv_color_hex(WHITE), 0);
    lv_obj_set_style_border_width(card, 2, 0);
    s_popup_label = label(card, 0, 0, 120, &lv_font_montserrat_20, LV_TEXT_ALIGN_CENTER);
    lv_obj_center(s_popup_label);
    visible(s_popup, false);
    s_popup_timer = lv_timer_create(hide_popup, 3000, NULL);
    lv_timer_pause(s_popup_timer);
    visible(s_matchup, false);
}

const char *football_ui_next_mode(void)
{
    s_mode = (football_view_t)((s_mode + 1) % MODE_COUNT);
    text(s_popup_label, s_mode == ANFIELD ? "ANFIELD" : s_names[s_mode]);
    visible(s_popup, true);
    lv_obj_move_foreground(s_popup);
    lv_timer_reset(s_popup_timer);
    lv_timer_resume(s_popup_timer);
    return s_names[s_mode];
}

static void team_name(const football_team_t *team, char *out, size_t size)
{
    const char *name = team->name;
    if (!strcmp(team->id, "364")) name = "Liverpool FC";
    else if (!strcmp(name, "Manchester United")) name = "Man United";
    snprintf(out, size, "%s", name);
    for (char *p = out; *p; ++p) *p = (char)toupper((unsigned char)*p);
}

static const char *match_status(const football_match_t *match)
{
    if (strstr(match->status, "HALF_TIME")) return "HT";
    if (strstr(match->status, "SUSPEND")) return "SUSPENDED";
    return match->state == FOOTBALL_MATCH_LIVE ? "LIVE" : "FT";
}

static void anfield(const football_match_t *match)
{
    const football_team_t *teams[] = {&match->home, &match->away};
    char names[2][80];
    for (unsigned row = 0; row < 2; ++row) {
        team_name(teams[row], names[row], sizeof(names[row]));
    }
    time_t now = time(NULL);
    struct tm local;
    localtime_r(&now, &local);
    char clock[16] = "--:--";
    if (local.tm_year >= 120) strftime(clock, sizeof(clock), "%H:%M", &local);
    const char *game_clock = match->clock[0] ? match->clock : match_status(match);
    if (strstr(match->status, "HALF_TIME")) game_clock = "HT";
    char upper_clock[sizeof(match->clock)];
    snprintf(upper_clock, sizeof(upper_clock), "%s", game_clock);
    for (char *p = upper_clock; *p; ++p) *p = (char)toupper((unsigned char)*p);

    // Choose one size for both rows, including scores and clocks. A shared
    // line height and center keep capital letters and digits aligned.
    lv_obj_t *objects[] = {s_names_labels[0], s_scores[0], s_wall_clock,
                           s_names_labels[1], s_scores[1], s_match_clock};
    const char *values[] = {names[0], teams[0]->score, clock,
                            names[1], teams[1]->score, upper_clock};
    const int widths[] = {127, 28, 55, 127, 28, 58};
    const lv_font_t *fonts[] = {&football_arial_narrow_bold_24, &football_arial_narrow_bold_22,
                                &football_arial_narrow_bold_20, &football_arial_narrow_bold_16};
    const lv_font_t *font = fonts[3];
    for (unsigned candidate = 0; candidate < 4; ++candidate) {
        bool fits = true;
        for (unsigned i = 0; i < 6; ++i) {
            lv_point_t measured;
            lv_text_get_size(&measured, values[i], fonts[candidate], 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
            if (measured.x > widths[i]) fits = false;
        }
        if (fits) { font = fonts[candidate]; break; }
    }
    for (unsigned i = 0; i < 6; ++i) {
        if (lv_obj_get_style_text_font(objects[i], 0) != font) {
            lv_obj_set_style_text_font(objects[i], font, 0);
        }
        lv_obj_set_y(objects[i], (i < 3 ? 43 : 88) - font->line_height / 2);
        text(objects[i], values[i]);
    }
}

static void matchup(const football_match_t *match)
{
    bool upcoming = s_mode == UPCOMING;
    visible(s_scoreline, !upcoming);
    if (!upcoming) {
        char score[40];
        snprintf(score, sizeof(score), "%s - %s", match->home.score, match->away.score);
        fit(s_scoreline, score, 104, true);
    }
    lv_obj_set_y(s_date, upcoming ? 40 : 52);
    lv_obj_set_y(s_kickoff, upcoming ? 58 : 68);
    lv_obj_set_y(s_zone, upcoming ? 86 : 97);
    const football_team_t *teams[] = {&match->home, &match->away};
    text(s_heading, !upcoming && match->state == FOOTBALL_MATCH_LIVE ? "LIVE MATCH" : "");
    for (unsigned side = 0; side < 2; ++side) {
        const lv_image_dsc_t *image = football_logo_find(teams[side]);
        if (image && lv_image_get_src(s_logos[side]) != image) lv_image_set_src(s_logos[side], image);
        visible(s_logos[side], image != NULL);
        visible(s_logo_fallback[side], image == NULL);
        fit(s_logo_fallback[side], teams[side]->abbreviation, 64, false);
        fit(s_abbreviations[side], teams[side]->abbreviation, 64, false);
        if (image) {
            lv_obj_set_pos(s_logos[side], (side ? 173 : 3) + (64 - image->header.w) / 2,
                           27 + (64 - image->header.h) / 2);
        }
    }
    struct tm local;
    localtime_r(&match->kickoff, &local);
    char date[32], clock[16], zone[16];
    strftime(date, sizeof(date), "%b %d, %Y", &local);
    strftime(clock, sizeof(clock), "%H:%M", &local);
    strftime(zone, sizeof(zone), "%Z", &local);
    text(s_date, date);
    text(s_kickoff, match->time_confirmed ? clock : "TBD");
    text(s_zone, match->time_confirmed ? zone : "");
}

void football_ui_render(const football_matches_t *matches,
                        const football_wifi_status_t *wifi,
                        const football_network_status_t *network)
{
    const football_match_t *match = s_mode == UPCOMING ? &matches->next : &matches->current;
    visible(s_anfield, match->valid && s_mode == ANFIELD);
    visible(s_matchup, match->valid && s_mode != ANFIELD);
    visible(s_empty, !match->valid);
    if (match->valid) {
        if (s_mode == ANFIELD) anfield(match);
        else matchup(match);
    } else {
        text(s_empty, !matches->updated_at ? (s_mode == ANFIELD ? "LOADING MATCH DATA..." : "Loading match data...") :
             s_mode == UPCOMING ? "No upcoming fixture" :
             s_mode == ANFIELD ? "NO RECENT MATCH FOUND" : "No recent match found");
    }
    char footer[100];
    const char *status = match->valid ? (s_mode == UPCOMING ? "UPCOMING" : match_status(match)) : "";
    if (wifi->phase == FOOTBALL_WIFI_NOT_CONFIGURED) snprintf(footer, sizeof(footer), "Set Wi-Fi in menuconfig");
    else if (wifi->phase != FOOTBALL_WIFI_CONNECTED) {
        snprintf(footer, sizeof(footer), "%s%s%s", matches->updated_at ? "OFFLINE" : "Connecting to Wi-Fi...",
                 *status ? " | " : "", status);
    } else if (matches->stale) snprintf(footer, sizeof(footer), "STALE DATA%s%s", *status ? " | " : "", status);
    else if (!matches->updated_at) snprintf(footer, sizeof(footer), "%s", network->title);
    else snprintf(footer, sizeof(footer), "%s", status);
    if (s_mode == ANFIELD) {
        for (char *p = footer; *p; ++p) *p = (char)toupper((unsigned char)*p);
    }
    // Center the loading subtitle halfway between the screen center and bottom.
    lv_obj_set_y(s_footer, !matches->updated_at
        ? 101 - lv_font_montserrat_12.line_height / 2 : 119);
    text(s_footer, footer);
}

void football_ui_detach_logo(const lv_image_dsc_t *image)
{
    if (!s_logos[0]) return; // Optional diagnostic-only screen has no images.
    for (unsigned side = 0; side < 2; ++side) {
        if (lv_image_get_src(s_logos[side]) == image) {
            visible(s_logos[side], false);
            lv_image_set_src(s_logos[side], NULL);
            visible(s_logo_fallback[side], true);
        }
    }
}
