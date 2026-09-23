package main

import (
	"encoding/json"
	"fmt"
	"io"
	"net/http"
	"regexp"
	"time"
)

// Configuration
const teamID = "364" // 364 = Liverpool FC. Change to any ESPN soccer team ID.
// Other ESPN team IDs: 660=USMNT, 655=Saudi Arabia, 382=Man City, 478=France, 464=Norway

// URLs
const (
	coreEventsURL = "https://sports.core.api.espn.com/v2/sports/soccer/teams/" + teamID + "/events?limit=20"
	summaryFmt    = "https://site.api.espn.com/apis/site/v2/sports/soccer/%s/summary?event=%s"
)

var (
	httpClient    = &http.Client{Timeout: 10 * time.Second}
	leagueEventRe = regexp.MustCompile(`leagues/([^/]+)/events/(\d+)`)
)

// ── ESPN JSON structs ─────────────────────────────────────────────────────────

type coreEventsResp struct {
	Items []struct {
		Ref string `json:"$ref"`
	} `json:"items"`
}

type summaryStatusType struct {
	State string `json:"state"`
}

type summaryStatus struct {
	DisplayClock *string           `json:"displayClock"`
	Type         summaryStatusType `json:"type"`
}

type summaryTeamLogo struct {
	Href string `json:"href"`
}

type summaryTeam struct {
	Abbreviation string            `json:"abbreviation"`
	DisplayName  string            `json:"displayName"`
	Logos        []summaryTeamLogo `json:"logos"`
}

func (t summaryTeam) LogoURL() string {
	if len(t.Logos) > 0 {
		return t.Logos[0].Href
	}
	return ""
}

type summaryCompetitor struct {
	ID       string      `json:"id"`
	HomeAway string      `json:"homeAway"`
	Score    interface{} `json:"score"` // number or nil
	Team     summaryTeam `json:"team"`
}

type summaryCompetition struct {
	Date        string              `json:"date"`
	Status      summaryStatus       `json:"status"`
	Competitors []summaryCompetitor `json:"competitors"`
}

type summaryHeader struct {
	Competitions []summaryCompetition `json:"competitions"`
}

type summaryResp struct {
	Header summaryHeader `json:"header"`
}

// ── Output structs ────────────────────────────────────────────────────────────

// currentMatch describes a match that is live or just finished.
type currentMatch struct {
	HomeTeam     string `json:"home_team"`
	AwayTeam     string `json:"away_team"`
	HomeTeamFull string `json:"home_team_full,omitempty"`
	AwayTeamFull string `json:"away_team_full,omitempty"`
	HomeScore    string `json:"home_score"`
	AwayScore    string `json:"away_score"`
	HomeImageURL string `json:"home_image_url,omitempty"`
	AwayImageURL string `json:"away_image_url,omitempty"`
	MatchClock   string `json:"match_clock"`
}

// nextMatch describes the next scheduled match.
type nextMatch struct {
	Date             string `json:"date"`                    // YYYY-MM-DD UTC
	Time             string `json:"time"`                    // HH:MMZ
	Opponent         string `json:"opponent"`                // abbreviation
	OpponentFull     string `json:"opponent_full,omitempty"` // full display name
	OpponentImageURL string `json:"opponent_image_url,omitempty"`
}

// response is the top-level Lambda output.
// game_state values: "in", "pre", "post", "none"
//   - "in":   match is live       → current_match populated, next_match null
//   - "post": match finished today → current_match populated, next_match populated if available
//   - "pre":  match today, not yet kicked off → current_match null, next_match populated
//   - "none": no match today       → current_match null, next_match populated if available
type response struct {
	GameState    string        `json:"game_state"`
	SleepSeconds int           `json:"sleep_seconds"`
	CurrentMatch *currentMatch `json:"current_match"`
	NextMatch    *nextMatch    `json:"next_match"`
}

func noneResponse() response {
	return response{GameState: "none", SleepSeconds: 43200}
}

// ── Helpers ───────────────────────────────────────────────────────────────────

func fetchJSON(url string, dest interface{}) error {
	req, _ := http.NewRequest("GET", url, nil)
	resp, err := httpClient.Do(req)
	if err != nil {
		return err
	}
	defer resp.Body.Close()
	if resp.StatusCode != 200 {
		return fmt.Errorf("ESPN %d: %s", resp.StatusCode, url)
	}
	body, err := io.ReadAll(resp.Body)
	if err != nil {
		return err
	}
	return json.Unmarshal(body, dest)
}

func parseDate(s string) (time.Time, error) {
	t, err := time.Parse(time.RFC3339, s)
	if err != nil {
		t, err = time.Parse("2006-01-02T15:04Z", s)
	}
	return t, err
}

func sameUTCDay(a, b time.Time) bool {
	y1, m1, d1 := a.UTC().Date()
	y2, m2, d2 := b.UTC().Date()
	return y1 == y2 && m1 == m2 && d1 == d2
}

func scoreStr(v interface{}) string {
	if v == nil {
		return ""
	}
	switch s := v.(type) {
	case float64:
		return fmt.Sprintf("%.0f", s)
	case string:
		return s
	}
	return fmt.Sprintf("%v", v)
}

func clockStr(p *string) string {
	if p == nil {
		return ""
	}
	return *p
}

// opponentOf returns the competitor that is not our configured team.
func opponentOf(comps []summaryCompetitor) *summaryCompetitor {
	for i := range comps {
		if comps[i].ID != teamID {
			return &comps[i]
		}
	}
	return nil
}

// homeAwayOf returns the home and away competitors.
func homeAwayOf(comps []summaryCompetitor) (home, away summaryCompetitor) {
	for _, c := range comps {
		if c.HomeAway == "home" {
			home = c
		} else {
			away = c
		}
	}
	return
}

// findNextMatch scans event refs starting at startIdx for the first future
// "pre" event and returns a populated nextMatch, or nil if none found.
func findNextMatch(items []struct {
	Ref string `json:"$ref"`
}, startIdx int, now time.Time) *nextMatch {
	fmt.Printf("[findNextMatch] scanning from idx=%d, total=%d\n", startIdx, len(items))
	for i := startIdx; i < len(items); i++ {
		m := leagueEventRe.FindStringSubmatch(items[i].Ref)
		if m == nil {
			fmt.Printf("[findNextMatch] idx=%d: ref did not match regex, skipping\n", i)
			continue
		}
		league, eventID := m[1], m[2]

		var s summaryResp
		if err := fetchJSON(fmt.Sprintf(summaryFmt, league, eventID), &s); err != nil {
			fmt.Printf("[findNextMatch] idx=%d: ERROR fetching summary for event %s: %v\n", i, eventID, err)
			continue
		}
		if len(s.Header.Competitions) == 0 {
			fmt.Printf("[findNextMatch] idx=%d: no competitions, skipping\n", i)
			continue
		}

		comp := s.Header.Competitions[0]
		state := comp.Status.Type.State
		kickoff, err := parseDate(comp.Date)
		if err != nil {
			fmt.Printf("[findNextMatch] idx=%d: ERROR parsing date %q: %v\n", i, comp.Date, err)
			continue
		}
		fmt.Printf("[findNextMatch] idx=%d: event=%s state=%s kickoff=%s after=%v\n",
			i, eventID, state, kickoff.UTC().Format(time.RFC3339), kickoff.After(now))

		if state != "pre" {
			fmt.Printf("[findNextMatch] idx=%d: state is %q not pre, skipping\n", i, state)
			continue
		}
		if !kickoff.After(now) {
			fmt.Printf("[findNextMatch] idx=%d: kickoff is not in the future, skipping\n", i)
			continue
		}

		opp := opponentOf(comp.Competitors)
		nm := &nextMatch{
			Date:     kickoff.UTC().Format("2006-01-02"),
			Time:     kickoff.UTC().Format("15:04") + "Z",
			Opponent: "",
		}
		if opp != nil {
			nm.Opponent = opp.Team.Abbreviation
			nm.OpponentFull = opp.Team.DisplayName
			nm.OpponentImageURL = opp.Team.LogoURL()
		}
		fmt.Printf("[findNextMatch] found next match: %s vs %s on %s\n", eventID, nm.Opponent, nm.Date)
		return nm
	}
	fmt.Println("[findNextMatch] no future pre event found, returning nil")
	return nil
}

// ── Core logic ────────────────────────────────────────────────────────────────

func run() response {
	// Step 1: fetch the team's event list
	var core coreEventsResp
	if err := fetchJSON(coreEventsURL, &core); err != nil {
		fmt.Printf("[run] ERROR fetching events list: %v\n", err)
		return noneResponse()
	}
	if len(core.Items) == 0 {
		fmt.Println("[run] ERROR: events list is empty")
		return noneResponse()
	}
	fmt.Printf("[run] Fetched %d events, now=%s\n", len(core.Items), time.Now().UTC().Format(time.RFC3339))

	now := time.Now().UTC()

	// Step 2: iterate events chronologically, find the first relevant one
	for idx, item := range core.Items {
		m := leagueEventRe.FindStringSubmatch(item.Ref)
		if m == nil {
			fmt.Printf("[run] event[%d]: ref did not match regex, skipping (%s)\n", idx, item.Ref)
			continue
		}
		league, eventID := m[1], m[2]

		var s summaryResp
		summaryURL := fmt.Sprintf(summaryFmt, league, eventID)
		if err := fetchJSON(summaryURL, &s); err != nil {
			fmt.Printf("[run] event[%d]: ERROR fetching summary %s: %v\n", idx, summaryURL, err)
			continue
		}
		if len(s.Header.Competitions) == 0 {
			fmt.Printf("[run] event[%d]: no competitions in summary, skipping\n", idx)
			continue
		}

		comp := s.Header.Competitions[0]
		state := comp.Status.Type.State

		kickoff, err := parseDate(comp.Date)
		if err != nil {
			fmt.Printf("[run] event[%d]: ERROR parsing date %q: %v\n", idx, comp.Date, err)
			continue
		}

		home, away := homeAwayOf(comp.Competitors)
		fmt.Printf("[run] event[%d]: id=%s state=%s kickoff=%s home=%s away=%s sameDay=%v\n",
			idx, eventID, state, kickoff.UTC().Format(time.RFC3339),
			home.Team.Abbreviation, away.Team.Abbreviation,
			sameUTCDay(kickoff, now))

		switch state {
		case "pre":
			// Build next_match from this event itself
			opp := opponentOf(comp.Competitors)
			nm := &nextMatch{
				Date:     kickoff.UTC().Format("2006-01-02"),
				Time:     kickoff.UTC().Format("15:04") + "Z",
				Opponent: "",
			}
			if opp != nil {
				nm.Opponent = opp.Team.Abbreviation
				nm.OpponentFull = opp.Team.DisplayName
				nm.OpponentImageURL = opp.Team.LogoURL()
			}

			if !sameUTCDay(kickoff, now) {
				fmt.Printf("[run] event[%d]: pre but not today → returning none+next_match\n", idx)
				return response{
					GameState:    "none",
					SleepSeconds: 43200,
					NextMatch:    nm,
				}
			}
			secs := int(time.Until(kickoff).Seconds())
			if secs < 1 {
				secs = 1
			}
			fmt.Printf("[run] event[%d]: pre today, kickoff in %ds → returning pre\n", idx, secs)
			return response{
				GameState:    "pre",
				SleepSeconds: secs,
				NextMatch:    nm,
			}

		case "in":
			fmt.Printf("[run] event[%d]: in-progress → returning in\n", idx)
			return response{
				GameState:    "in",
				SleepSeconds: 60,
				CurrentMatch: &currentMatch{
					HomeTeam:     home.Team.Abbreviation,
					AwayTeam:     away.Team.Abbreviation,
					HomeTeamFull: home.Team.DisplayName,
					AwayTeamFull: away.Team.DisplayName,
					HomeScore:    scoreStr(home.Score),
					AwayScore:    scoreStr(away.Score),
					HomeImageURL: home.Team.LogoURL(),
					AwayImageURL: away.Team.LogoURL(),
					MatchClock:   clockStr(comp.Status.DisplayClock),
				},
			}

		case "post":
			if sameUTCDay(kickoff, now) {
				fmt.Printf("[run] event[%d]: post today → returning post, searching ahead for next match\n", idx)
				return response{
					GameState:    "post",
					SleepSeconds: 43200,
					CurrentMatch: &currentMatch{
						HomeTeam:     home.Team.Abbreviation,
						AwayTeam:     away.Team.Abbreviation,
						HomeTeamFull: home.Team.DisplayName,
						AwayTeamFull: away.Team.DisplayName,
						HomeScore:    scoreStr(home.Score),
						AwayScore:    scoreStr(away.Score),
						HomeImageURL: home.Team.LogoURL(),
						AwayImageURL: away.Team.LogoURL(),
						MatchClock:   clockStr(comp.Status.DisplayClock),
					},
					NextMatch: findNextMatch(core.Items, idx+1, now),
				}
			}
			fmt.Printf("[run] event[%d]: post but not today → continuing scan\n", idx)
			continue

		default:
			fmt.Printf("[run] event[%d]: unknown state %q → skipping\n", idx, state)
		}
	}

	fmt.Println("[run] Exhausted all events without a match → returning none")
	return noneResponse()
}
