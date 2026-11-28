#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>
#include "cJSON.h"

typedef enum {
    FOOTBALL_MATCH_OTHER,
    FOOTBALL_MATCH_SCHEDULED,
    FOOTBALL_MATCH_LIVE,
    FOOTBALL_MATCH_FINAL,
} football_match_state_t;

typedef struct {
    char id[24];
    char abbreviation[16];
    char name[80];
    char logo_url[256];
    char score[16];
} football_team_t;

typedef struct {
    bool valid;
    bool time_confirmed;
    char id[24];
    char league[48];
    time_t kickoff;
    football_match_state_t state;
    char status[48];
    char clock[32];
    football_team_t home;
    football_team_t away;
} football_match_t;

typedef struct {
    football_match_t current; // live, otherwise latest completed
    football_match_t next;
    bool stale;
    time_t updated_at;
} football_matches_t;

bool football_parse_utc(const char *text, time_t *utc);
bool football_parse_event(const cJSON *event, const char *team_id,
                          const char *league, football_match_t *match);
// Merge into a caller-owned candidate; never publish a partial network refresh.
bool football_merge_schedule(const cJSON *root, const char *team_id, time_t now,
                             football_matches_t *matches, unsigned *event_count);
uint32_t football_poll_seconds(const football_matches_t *matches, time_t now,
                               uint32_t live_seconds);
uint32_t football_error_wait(int http_status, uint32_t retry_after, unsigned failures);
uint32_t football_retry_after_seconds(const char *value, time_t now);
void football_format_kickoff(const football_match_t *match, char *text, size_t size);
