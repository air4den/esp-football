#include "espn_data.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const cJSON *field(const cJSON *object, const char *key)
{
    return cJSON_GetObjectItemCaseSensitive(object, key);
}

static const char *string(const cJSON *value)
{
    return cJSON_IsString(value) ? value->valuestring : "";
}

static void copy_value(char *out, size_t size, const cJSON *value)
{
    if (cJSON_IsNumber(value)) snprintf(out, size, "%.0f", value->valuedouble);
    else snprintf(out, size, "%s", string(value));
}

bool football_parse_utc(const char *text, time_t *utc)
{
    if (!text || !utc) return false;
    struct tm tm = {0};
    int year, month, used = 0;
    if (sscanf(text, "%4d-%2d-%2dT%2d:%2d%n", &year, &month, &tm.tm_mday,
               &tm.tm_hour, &tm.tm_min, &used) != 5) return false;
    const char *end = text + used;
    if (*end == ':') {
        int consumed = 0;
        if (sscanf(end, ":%2d%n", &tm.tm_sec, &consumed) != 1) return false;
        end += consumed;
    }
    if (*end == '.') {
        ++end;
        if (!isdigit((unsigned char)*end)) return false;
        while (isdigit((unsigned char)*end)) ++end;
    }
    // ESPN uses UTC Z timestamps; reject unrecognized timezone formats.
    if (strcmp(end, "Z") || year < 1970 || year > 2100 || month < 1 || month > 12 ||
        tm.tm_mday < 1 || tm.tm_mday > 31 || tm.tm_hour < 0 || tm.tm_hour > 23 ||
        tm.tm_min < 0 || tm.tm_min > 59 || tm.tm_sec < 0 || tm.tm_sec > 59) return false;
    tm.tm_year = year - 1900;
    tm.tm_mon = month - 1;
    int day = tm.tm_mday;
    struct tm check;
    *utc = timegm(&tm);
    gmtime_r(utc, &check);
    return check.tm_year == year - 1900 && check.tm_mon == month - 1 &&
           check.tm_mday == day;
}

static bool read_team(const cJSON *competitor, football_team_t *out)
{
    const cJSON *team = field(competitor, "team");
    copy_value(out->id, sizeof(out->id), field(team, "id"));
    copy_value(out->name, sizeof(out->name), field(team, "displayName"));
    copy_value(out->abbreviation, sizeof(out->abbreviation), field(team, "abbreviation"));
    const cJSON *logo = field(team, "logo");
    if (!cJSON_IsString(logo)) {
        logo = field(cJSON_GetArrayItem(field(team, "logos"), 0), "href");
    }
    copy_value(out->logo_url, sizeof(out->logo_url), logo);
    const cJSON *score = field(competitor, "score");
    if (cJSON_IsObject(score)) {
        const cJSON *display = field(score, "displayValue");
        score = cJSON_IsString(display) ? display : field(score, "value");
    }
    copy_value(out->score, sizeof(out->score), score);
    if (!out->score[0]) snprintf(out->score, sizeof(out->score), "--");
    return out->id[0] && out->name[0] && out->abbreviation[0];
}

bool football_parse_event(const cJSON *event, const char *team_id,
                          const char *league, football_match_t *match)
{
    memset(match, 0, sizeof(*match));
    const cJSON *competition = cJSON_GetArrayItem(field(event, "competitions"), 0);
    const cJSON *status = field(competition, "status");
    if (!cJSON_IsObject(status)) status = field(event, "status");
    const cJSON *type = field(status, "type");
    const char *state = string(field(type, "state"));
    copy_value(match->status, sizeof(match->status), field(type, "name"));
    copy_value(match->clock, sizeof(match->clock), field(status, "displayClock"));
    copy_value(match->id, sizeof(match->id), field(event, "id"));
    const char *slug = string(field(field(event, "league"), "slug"));
    snprintf(match->league, sizeof(match->league), "%s", *slug ? slug : league);
    const cJSON *date = field(competition, "date");
    if (!cJSON_IsString(date)) date = field(event, "date");
    if (!football_parse_utc(string(date), &match->kickoff) || !match->id[0]) return false;
    const cJSON *time_valid = field(competition, "timeValid");
    if (!cJSON_IsBool(time_valid)) time_valid = field(event, "timeValid");
    // Explicit TBD means the date can be useful, but not the time of day.
    match->time_confirmed = !cJSON_IsFalse(time_valid) &&
                            strcmp(match->status, "STATUS_TIME_TBD") != 0;
    bool have_home = false, have_away = false;
    const cJSON *competitor;
    cJSON_ArrayForEach(competitor, field(competition, "competitors")) {
        const char *role = string(field(competitor, "homeAway"));
        if (!strcmp(role, "home")) {
            if (have_home) return false;
            have_home = read_team(competitor, &match->home);
        } else if (!strcmp(role, "away")) {
            if (have_away) return false;
            have_away = read_team(competitor, &match->away);
        }
    }
    if (!have_home || !have_away ||
        (strcmp(match->home.id, team_id) && strcmp(match->away.id, team_id))) return false;
    // Suspended games remain eligible as current when ESPN marks them live.
    bool excluded = strstr(match->status, "POSTPON") || strstr(match->status, "CANCEL") ||
                    strstr(match->status, "ABANDON");
    if (!excluded) {
        if (!strcmp(state, "in")) match->state = FOOTBALL_MATCH_LIVE;
        else if (!strcmp(state, "post") && cJSON_IsTrue(field(type, "completed"))) {
            match->state = FOOTBALL_MATCH_FINAL;
        } else if (!strcmp(state, "pre")) match->state = FOOTBALL_MATCH_SCHEDULED;
    }
    match->valid = true;
    return true;
}

static void consider(const football_match_t *match, time_t now, football_matches_t *matches)
{
    if (match->state == FOOTBALL_MATCH_LIVE || match->state == FOOTBALL_MATCH_FINAL) {
        const football_match_t *old = &matches->current;
        if (!old->valid || !strcmp(match->id, old->id) ||
            (match->state == FOOTBALL_MATCH_LIVE && old->state != FOOTBALL_MATCH_LIVE) ||
            (match->state == old->state && match->kickoff >= old->kickoff)) {
            matches->current = *match;
        }
        if (matches->next.valid && !strcmp(matches->next.id, matches->current.id)) {
            matches->next.valid = false;
        }
    } else if (match->state == FOOTBALL_MATCH_SCHEDULED && match->kickoff >= now - 6 * 3600) {
        if (matches->current.valid && !strcmp(matches->current.id, match->id)) return;
        if (!matches->next.valid || match->kickoff < matches->next.kickoff) matches->next = *match;
    }
}

bool football_merge_schedule(const cJSON *root, const char *team_id, time_t now,
                             football_matches_t *matches, unsigned *event_count)
{
    const cJSON *events = field(root, "events");
    if (!cJSON_IsArray(events)) return false;
    // A response for another team must not erase a valid cached snapshot.
    char response_team[24];
    copy_value(response_team, sizeof(response_team), field(field(root, "team"), "id"));
    if (response_team[0] && strcmp(response_team, team_id)) return false;
    const cJSON *event;
    unsigned parsed = 0;
    // Resolve current/recent first, then upcoming. A duplicated event still
    // marked "pre" must not appear as NEXT alongside its live/final version.
    for (unsigned pass = 0; pass < 2; ++pass) {
        cJSON_ArrayForEach(event, events) {
            football_match_t match;
            if (football_parse_event(event, team_id, "", &match)) {
                if (!pass) ++parsed;
                if ((match.state == FOOTBALL_MATCH_SCHEDULED) == (pass == 1)) {
                    consider(&match, now, matches);
                }
            }
        }
    }
    if (event_count) *event_count += parsed;
    // Empty schedules are legitimate; a nonempty, wholly unreadable response is not.
    return cJSON_GetArraySize(events) == 0 || parsed > 0;
}

uint32_t football_poll_seconds(const football_matches_t *matches, time_t now,
                               uint32_t live_seconds)
{
    if (matches->current.valid && matches->current.state == FOOTBALL_MATCH_LIVE) return live_seconds;
    if (!matches->next.valid) return 4 * 3600;
    double until = difftime(matches->next.kickoff, now);
    if (matches->next.time_confirmed && until <= 3600) return 60;
    // Wake at the start of the pre-kickoff hour rather than sleeping through it.
    if (matches->next.time_confirmed && until < 2 * 3600) return (uint32_t)(until - 3600);
    return 3600;
}

void football_format_kickoff(const football_match_t *match, char *text, size_t size)
{
    struct tm local;
    localtime_r(&match->kickoff, &local);
    strftime(text, size, match->time_confirmed ? "%b %d, %Y %H:%M %Z" : "%b %d, %Y TBD", &local);
}

uint32_t football_error_wait(int http_status, uint32_t retry_after, unsigned failures)
{
    unsigned shift = failures > 6 ? 5 : (failures ? failures - 1 : 0);
    uint32_t delay = 30U << shift;
    if (delay > 900) delay = 900;
    if (http_status == 429 && delay < 900) delay = 900;
    if (http_status == 403) delay = 4 * 3600;
    return retry_after > delay ? retry_after : delay;
}

uint32_t football_retry_after_seconds(const char *value, time_t now)
{
    if (!value || !*value) return 0;
    char *end;
    unsigned long seconds = strtoul(value, &end, 10);
    if (isdigit((unsigned char)*value) && !*end && seconds <= UINT32_MAX) return (uint32_t)seconds;
    struct tm utc = {0};
    end = strptime(value, "%a, %d %b %Y %H:%M:%S GMT", &utc);
    if (end && !*end) {
        double delay = difftime(timegm(&utc), now);
        if (delay > 0 && delay <= UINT32_MAX) return (uint32_t)delay;
    }
    return 0;
}
