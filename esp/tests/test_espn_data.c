#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "espn_data.h"

static time_t utc(const char *text)
{
    time_t value;
    assert(football_parse_utc(text, &value));
    return value;
}

static cJSON *event(const char *id, const char *date, const char *state,
                    const char *status, const char *score)
{
    char json[1800];
    snprintf(json, sizeof(json),
        "{\"id\":\"%s\",\"date\":\"%s\",\"league\":{\"slug\":\"eng.1\"},"
        "\"competitions\":[{\"timeValid\":true,\"status\":{\"displayClock\":\"45'+2'\","
        "\"type\":{\"state\":\"%s\",\"name\":\"%s\",\"completed\":%s}},"
        // Away first deliberately: position in the array is not home/away order.
        "\"competitors\":[{\"homeAway\":\"away\",\"score\":%s,"
        "\"team\":{\"id\":\"364\",\"displayName\":\"Liverpool\",\"abbreviation\":\"LIV\","
        "\"logos\":[{\"href\":\"https://example.test/liv.png\"}]}},"
        "{\"homeAway\":\"home\",\"score\":0,\"team\":{\"id\":\"368\","
        "\"displayName\":\"Everton\",\"abbreviation\":\"EVE\",\"logo\":\"https://example.test/eve.png\"}}]}]}",
        id, date, state, status, !strcmp(state, "post") ? "true" : "false", score);
    cJSON *root = cJSON_Parse(json);
    assert(root);
    return root;
}

static cJSON *schedule(void)
{
    return cJSON_Parse("{\"team\":{\"id\":\"364\"},\"events\":[]}");
}

static void add(cJSON *root, cJSON *item)
{
    cJSON_AddItemToArray(cJSON_GetObjectItemCaseSensitive(root, "events"), item);
}

static void test_selection(void)
{
    time_t now = utc("2026-11-27T20:00Z");
    cJSON *root = schedule();
    add(root, event("later", "2026-12-05T15:00Z", "pre", "STATUS_SCHEDULED", "null"));
    add(root, event("latest", "2026-11-25T20:00Z", "post", "STATUS_FULL_TIME", "{\"displayValue\":\"3\",\"value\":3}"));
    add(root, event("old", "2026-11-20T20:00Z", "post", "STATUS_FULL_TIME", "\"1\""));
    add(root, event("postponed", "2026-11-28T15:00Z", "pre", "STATUS_POSTPONED", "null"));
    add(root, event("next", "2026-11-29T12:00Z", "pre", "STATUS_SCHEDULED", "null"));
    add(root, event("cancelled", "2026-11-26T20:00Z", "post", "STATUS_CANCELED", "null"));
    football_matches_t matches = {0};
    unsigned count = 0;
    assert(football_merge_schedule(root, "364", now, &matches, &count));
    assert(count == 6);
    assert(!strcmp(matches.current.id, "latest"));
    assert(!strcmp(matches.next.id, "next"));
    assert(!strcmp(matches.current.home.abbreviation, "EVE"));
    assert(!strcmp(matches.current.away.score, "3"));
    assert(!strcmp(matches.current.home.logo_url, "https://example.test/eve.png"));
    assert(!strcmp(matches.current.away.logo_url, "https://example.test/liv.png"));
    add(root, event("live", "2026-11-27T19:00Z", "in", "STATUS_IN_PROGRESS", "2"));
    matches = (football_matches_t){0};
    assert(football_merge_schedule(root, "364", now, &matches, NULL));
    assert(!strcmp(matches.current.id, "live"));
    assert(!strcmp(matches.next.id, "next"));
    cJSON_Delete(root);

    root = schedule();
    add(root, event("duplicate", "2026-11-27T19:00Z", "pre", "STATUS_SCHEDULED", "null"));
    add(root, event("future", "2026-11-29T12:00Z", "pre", "STATUS_SCHEDULED", "null"));
    add(root, event("duplicate", "2026-11-27T19:00Z", "in", "STATUS_IN_PROGRESS", "1"));
    matches = (football_matches_t){0};
    assert(football_merge_schedule(root, "364", now, &matches, NULL));
    assert(!strcmp(matches.current.id, "duplicate"));
    assert(!strcmp(matches.next.id, "future"));
    cJSON_Delete(root);

    root = schedule();
    matches = (football_matches_t){0};
    assert(football_merge_schedule(root, "364", now, &matches, NULL));
    assert(!matches.current.valid && !matches.next.valid);
    add(root, cJSON_CreateObject());
    assert(!football_merge_schedule(root, "364", now, &matches, NULL));
    cJSON_Delete(root);
}

static void test_fields(void)
{
    cJSON *root = event("one", "2026-11-29T12:00Z", "pre", "STATUS_TIME_TBD", "{\"value\":2}");
    football_match_t match;
    assert(football_parse_event(root, "364", "eng.1", &match));
    assert(!match.time_confirmed);
    assert(!strcmp(match.away.score, "2"));
    assert(!football_parse_event(root, "999", "eng.1", &match));
    cJSON *competition = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(root, "competitions"), 0);
    cJSON_DeleteItemFromObjectCaseSensitive(competition, "competitors");
    assert(!football_parse_event(root, "364", "eng.1", &match));
    cJSON_Delete(root);

    root = schedule();
    add(root, event("ancient-pre", "2026-10-01T12:00Z", "pre", "STATUS_SCHEDULED", "null"));
    football_matches_t matches = {0};
    assert(football_merge_schedule(root, "364", utc("2026-11-27T20:00Z"), &matches, NULL));
    assert(!matches.next.valid);
    cJSON_Delete(root);
}

static void test_time_and_policy(void)
{
    time_t invalid;
    assert(!football_parse_utc("bad", &invalid));
    assert(!football_parse_utc("2026-02-30T12:00Z", &invalid));
    assert(!football_parse_utc("2026-11-29T25:00Z", &invalid));
    assert(!football_parse_utc("2026-11-29T12:00", &invalid));
    assert(utc("2026-11-29T12:00Z") == utc("2026-11-29T12:00:00.000Z"));
    setenv("TZ", "EST5EDT,M3.2.0,M11.1.0", 1);
    tzset();
    football_match_t match = {.time_confirmed = true, .kickoff = utc("2026-03-08T06:59Z")};
    char text[64];
    football_format_kickoff(&match, text, sizeof(text));
    assert(strstr(text, "01:59 EST"));
    match.kickoff = utc("2026-03-08T07:00Z");
    football_format_kickoff(&match, text, sizeof(text));
    assert(strstr(text, "03:00 EDT"));
    match.kickoff = utc("2026-11-01T06:00Z");
    football_format_kickoff(&match, text, sizeof(text));
    assert(strstr(text, "01:00 EST"));
    match.kickoff = utc("2027-01-01T02:00Z");
    football_format_kickoff(&match, text, sizeof(text));
    assert(strstr(text, "Dec 31, 2026 21:00 EST"));

    time_t now = utc("2026-11-27T20:00Z");
    football_matches_t matches = {0};
    assert(football_poll_seconds(&matches, now, 30) == 14400);
    matches.next = (football_match_t){.valid = true, .time_confirmed = true, .kickoff = now + 86400};
    assert(football_poll_seconds(&matches, now, 30) == 3600);
    matches.next.kickoff = now + 5400;
    assert(football_poll_seconds(&matches, now, 30) == 1800);
    matches.next.kickoff = now + 3600;
    assert(football_poll_seconds(&matches, now, 30) == 60);
    matches.current = (football_match_t){.valid = true, .state = FOOTBALL_MATCH_LIVE};
    assert(football_poll_seconds(&matches, now, 30) == 30);
    assert(football_poll_seconds(&matches, now, 10) == 10);
    assert(football_error_wait(0, 0, 1) == 30);
    assert(football_error_wait(500, 0, 2) == 60);
    assert(football_error_wait(500, 0, 20) == 900);
    assert(football_error_wait(429, 0, 1) == 900);
    assert(football_error_wait(429, 3600, 1) == 3600);
    assert(football_error_wait(403, 0, 1) == 14400);
    assert(football_retry_after_seconds("120", now) == 120);
    assert(football_retry_after_seconds("Fri, 27 Nov 2026 20:05:00 GMT", now) == 300);
    assert(football_retry_after_seconds("garbage", now) == 0);
}

// Optionally exercise real captured ESPN schedules through the same parser.
static void test_capture(const char *path)
{
    FILE *file = fopen(path, "rb");
    assert(file);
    assert(!fseek(file, 0, SEEK_END));
    long length = ftell(file);
    assert(length > 0);
    rewind(file);
    char *body = malloc((size_t)length + 1);
    assert(body && fread(body, 1, (size_t)length, file) == (size_t)length);
    body[length] = '\0';
    fclose(file);
    cJSON *json = cJSON_Parse(body);
    assert(json);
    football_matches_t matches = {0};
    unsigned count = 0;
    if (cJSON_GetObjectItemCaseSensitive(json, "events")) {
        assert(football_merge_schedule(json, "364", utc("2026-11-27T20:00Z"), &matches, &count));
        printf("Capture %s: %u parsed events, current=%s next=%s\n", path, count,
               matches.current.id, matches.next.id);
    } else {
        assert(football_parse_event(json, "364", "uefa.champions", &matches.current));
        assert(!strcmp(matches.current.id, "401915292"));
        assert(!strcmp(matches.current.away.score, "3"));
        printf("Capture %s: focused event %s parsed\n", path, matches.current.id);
    }
    cJSON_Delete(json);
    free(body);
}

int main(int argc, char **argv)
{
    test_selection();
    test_fields();
    test_time_and_policy();
    for (int i = 1; i < argc; ++i) test_capture(argv[i]);
    puts("ESPN selection, fields, UTC/DST, polling and cooldown tests passed.");
}
