# ESP Football — direct ESPN firmware plan

Status: user verified hotspot connection, D2, disconnection/retry and recovery.
User verified SNTP, HTTPS, 2 MB PSRAM and direct ESPN schedule discovery/selection.
Three modes, three-second overlays and bounded logo cache are implemented and
locally rendered. Firmware builds; display/logo board verification remains.
User will install ESP-IDF and run all flashing/monitor commands, sharing feedback.
Do not flash, reset, erase or open the device serial monitor on the user's behalf.

## Agreed requirements

- Adafruit ESP32-S3 Reverse TFT Feather, ST7789, 240×135 landscape.
- ESP connects directly to ESPN over HTTPS; no AWS service required.
- Keep `lambda-football/` intact as legacy/reference code.
- Default ESPN soccer team ID: 364 (Liverpool); configurable at build time.
- One D2 press cycles Anfield → Classic → Upcoming → Anfield (user confirmed).
- Every switch shows a red, white-bordered mode-name overlay for three seconds,
  with a single-color hard pixel shadow; another press resets its timer.
- All three modes remain selectable regardless of whether a match is live.
- Scoreboard is the startup mode. D0 and D1 have no application actions.
- Built-in D2 is hardcoded to GPIO2; there is no button-pin configuration option.
- Initial Wi-Fi target: phone hotspot, 2.4 GHz. Add campus eduroam later.
- All displayed wall-clock and kickoff times: US Eastern with DST, 24-hour format.
- “Lineup” means the two-team matchup, not individual starting players.

## Audio scope decision

YNWA playback is cancelled at the user's request. Keep the existing ESP32-S3
Feather and add no hardware. The Bose SoundLink Flex uses Bluetooth Classic audio
(A2DP); the Feather supports BLE only and has no supported direct audio path to
this speaker. There is no supported Wi-Fi, LE Audio or USB audio alternative for
this pairing. Do not implement song playback, audio assets, Bluetooth pairing,
D0 audio controls or a song-mode menuconfig option. D0 and D1 remain without
application actions; preserve D0's boot/flash function.

References:
- https://support.bose.com/article/soundlink-flex-speaker-specifications?language=en_CA
- https://support.bose.com/article/product-specifications-bose-soundlink-flex-portable-speaker-2nd-gen?language=en_US
- https://docs.espressif.com/projects/esp-idf/en/latest/esp32s3/api-guides/ble/overview.html

## Repository findings

The old plan understates progress. `esp/main/esp-football.c` already implements
panel initialization, LVGL widgets, Wi-Fi, SNTP, Lambda HTTP/JSON polling and two
selectable layouts. This is coded functionality, not hardware-verified functionality.

Problems to address:

- Button defaults to GPIO5 with pull-up/falling-edge logic. Built-in D2 is GPIO2,
  idle LOW and pressed HIGH.
- Startup stops permanently after ten Wi-Fi retries. Mode task starts only after
  Wi-Fi succeeds. Disconnect handling never clears the connected event bit.
- No disconnect reason logging to distinguish authentication, missing AP and DHCP.
- Credentials are compile-time configuration, not an implemented NVS setup flow.
  The documented local defaults file is not explicitly included by project CMake.
- HTTP response buffer silently truncates at 2 KB; no explicit certificate bundle
  is attached, and status codes are not checked before parsing JSON.
- Current state holds either current or upcoming information, rather than two
  independent match records. Firmware cannot discover an older result itself.
- Existing scoreboard combines both scores on one row; the photo has one score
  per team row. Logos are text placeholders, not downloaded images.
- Upcoming dates use full month names and times are displayed in raw UTC.
- Old plan proposes decoding PNGs using JPEG decoders; use a PNG-capable decoder.
- PSRAM exists on this board but is not explicitly enabled in repository defaults.
- GitHub workflow deploys Lambda on every push to main, including firmware changes.
- `idf.py` was unavailable on this shell PATH and no obvious Feather USB serial
  port was visible. Build/flash validation requires locating/installing the toolchain
  and connecting the board; do not claim hardware success before that happens.

## Three screens

### 1. Anfield-style scoreboard

Solid red background, white uppercase team names, one team per row, with fixed
columns for name, score and clock. Use the photo as the visual reference:

```text
LIVERPOOL FC       7    18:16
MAN UNITED         0    90:00
```

Top-right is current Eastern wall-clock time. Bottom-right is ESPN match clock
while live, including halftime/extra-time status. For finished games show the
reported final clock when available, otherwise FT. Small FT/LIVE status can remove
ambiguity; an offline/stale indicator must be visible when updates fail.

Use the live match if one exists; otherwise the most recently completed match,
even if it was days/weeks ago. Do not substitute the upcoming fixture on this mode.
Use explicit short-name overrides for Liverpool and Manchester United where needed
to match the photo; use measured short names/abbreviations for other long names.
Prioritize fitting text into its column over clipping or overlapping scores.

### 3. Upcoming — next match

Home logo on left and away logo on right, with each team abbreviation underneath.
Center date/time, e.g. `Nov 29, 2026` and `07:00`, with a small NEXT identifier.
This is illustrative formatting, not a hardcoded fixture. Preserve home/away order
when Liverpool plays away. Show “No upcoming fixture” when none is published, and
“TBD” when ESPN has not confirmed the time.

### 2. Classic — current/recent match details

Reuse the Upcoming matchup layout, showing the same selected match as Anfield, with its original
kickoff date and time and a LIVE or LAST identifier. This screen shows matchup and
kickoff information, not player lineups. Show an explicit empty state if there is
no live/completed match available.
Include the home-away scoreline above the kickoff details.

All layouts must fit the physical 240×135 display. Real logo images are required;
abbreviations remain visible as a fallback if downloading/decoding a logo fails.

## ESPN data strategy

Use ESPN JSON endpoints directly rather than HTML scraping. These public endpoints
are not a supported, versioned service contract, so keep parsing isolated and
handle missing/changing fields without crashing.

Verified via local HTTPS requests during review:

- Results: `https://site.api.espn.com/apis/site/v2/sports/soccer/all/teams/364/schedule`
- Fixtures: same URL with `?fixture=true`.
- Both returned Liverpool events across competitions, including Premier League
  and Champions League, with home/away roles, logos, status and kickoff timestamps.
- Responses measured approximately 226 KB and 288 KB respectively. Scores can be
  objects containing `displayValue` and `value`, rather than plain strings.
- Legacy core team-events endpoint returned just one event in this check; it is
  not sufficient on its own to select both most recent result and next fixture.

Selection and updates:

1. Discover results and upcoming fixtures; merge/deduplicate by event ID.
2. Validate membership of configured team and use `homeAway`, not array order.
3. Independently select live event, latest completed event and earliest eligible
   upcoming event. Do not depend on response ordering or “today” checks.
4. Current/recent selection = live event if available, else latest completed event.
   Keep next match independent and populated during a live match.
5. Handle postponed/cancelled/abandoned events by explicit status; do not assume
   a past kickoff means the match finished. Handle halftime, extra time, penalties
   and unconfirmed kickoff times without inventing scores or time values.
6. Probe/verify a per-event endpoint in implementation for light live polling;
   use league/event identity from ESPN response links. Avoid downloading complete
   team schedules every 30 seconds. If necessary use a bounded scoreboard response.
7. Verify season/date parameters and prior-season fallback, especially early season
   or offseason. A failed discovery request must not erase a valid cached match.

Memory/transport requirements:

- Enable and verify PSRAM before depending on it. Download/parse one response at a
  time; bound response bytes, JSON allocations and decoded image dimensions.
- Start with bounded PSRAM-backed JSON parsing, record peak heap/PSRAM usage on
  hardware, and use event-wise streaming extraction if full JSON trees exceed
  the measured memory budget. Never simply enlarge the existing stack buffer.
- The existing 2 KB limit is an application buffer limit, not a board/network
  limit. Receive HTTP bodies in small chunks into bounded storage; chunked reads
  alone do not reduce the memory needed for a complete JSON tree. Retain only
  normalized match records after parsing. Choose final byte/allocation caps after
  checking available PSRAM alongside LVGL and TLS; 2 MB PSRAM does not guarantee
  that the raw response plus a full JSON tree and image buffers all fit together.
- Use HTTPS certificate verification with ESP-IDF certificate bundle. Synchronize
  time before verified requests and retry SNTP if initial synchronization fails.
- Check HTTP status; support chunked bodies/redirects within limits, timeouts and
  cleanup. Detect oversized/truncated responses and retain last valid snapshot.
- Normalize scores, names, kickoff UTC, status, clock, IDs and logo URLs into a
  small internal model; UI must not consume raw JSON.

Agreed refresh policy: configurable live event interval (default 30 seconds),
60 seconds within an hour of confirmed kickoff, schedules hourly with a known
fixture and every four hours when no fixture is published. Wake at the start of
the pre-kickoff hour; rediscover at transitions/reconnection. Errors back off from
30 seconds to 15 minutes; HTTP 429 waits at least 15 minutes, HTTP 403 four hours,
and longer Retry-After values prevail. Cooldowns survive reconnects within a boot.
Wall-clock UI updates are local and do not require requests.

## Proposed source structure

Keep ESP-IDF C and LVGL, splitting the existing large C file by responsibility:

```text
esp/main/
  esp-football.c       app startup and task coordination
  app_state.h/.c       match/team structs, snapshot mutex, selection helpers
  board.h/.c           existing panel setup, board pins, D2 debounce
  wifi_manager.h/.c    station connection, diagnostics, reconnect/backoff
  time_service.h/.c    SNTP, UTC parsing, Eastern/DST formatting
  http_client.h/.c     bounded verified HTTPS transport
  network_diagnostic.h/.c  temporary SNTP/DNS/ESPN connectivity checkpoint
  espn_client.h/.c     ESPN discovery, parsing and normalized match records
  logo_cache.h/.c      bounded PNG download/decode/cache with transparency
  ui.h/.c             three LVGL views, formatting, status indicators
  Kconfig.projbuild    team ID, timezone, credentials and polling configuration
  CMakeLists.txt       register modules and required IDF components
  idf_component.yml   retain LVGL/cJSON; add suitable PNG dependency if needed
esp/tests/            focused parser/selection/time fixtures and host tests
esp/sdkconfig.defaults
esp/sdkconfig.defaults.local.example  placeholder-only setup example
```

Avoid a separate FreeRTOS task per module. One network worker owns HTTP and logo
fetches; UI/input runs independently so Wi-Fi or HTTP delays cannot block D2.
Use a mutex to publish complete small data snapshots. Keep mode selection separate
from match state. All LVGL operations, including image replacement/freeing, occur
under the LVGL port lock. Do not hold that lock during network or JSON work.
D2 can use a short task poll/debounce with release detection; one press advances
exactly one mode and holding the button does not repeatedly advance.

Logo cache keys use team ID plus URL, with a small LRU budget for the selected
team and opponents. Prefer verified small CDN images where supported; otherwise
bound and downscale PNGs. Use PNG decoding with alpha, then an LVGL-compatible
pixel format. Allocate large images in PSRAM and retain buffers while LVGL uses them.

## Wi-Fi approach

First milestone: phone hotspot using local SSID/password configuration. Explicitly
load defaults plus the ignored local defaults file; document that existing
`sdkconfig` values can override defaults and provide menuconfig instructions.
Do not commit credentials or log passwords.

Initialize UI and input before attempting Wi-Fi. Track disconnected, connecting,
connected/IP-ready and retry states. Clear connectivity immediately on disconnect,
log reason codes, retry indefinitely with bounded delay, and wait for IP before
network operations. Keep UI responsive and retain cached data during outages.
Expose connection/data errors briefly on-screen, with detailed serial diagnostics.

Verify on-device: 2.4 GHz hotspot discovery, authentication, IP assignment, DNS,
SNTP, verified ESPN HTTPS, hotspot off/on recovery and cold boot without hotspot.
For iPhone use Maximize Compatibility where needed.

Later milestone: eduroam enterprise Wi-Fi as a separate configurable auth mode
using institution-specific EAP identity, credentials and CA/server validation.
Obtain campus requirements before implementing that profile. A personal-hotspot
password setup does not implement eduroam. Captive portal networks are a separate
case and are outside the first milestone.

## Implementation order and acceptance

### Immediate milestone: Wi-Fi implementation, then test together

Keep this first change small and independently testable. Implement only the board,
configuration and connection work needed to prove hotspot reliability; defer ESPN
parsing, logos and final screen layouts until the joint Wi-Fi checkpoint passes.

1. **Inspect the local build setup:** user installed ESP-IDF v6.1.1 using EIM.
   Activate with `source ~/.espressif/tools/activate_idf_v6.1.1.sh`; verified that
   `idf.py --version` reports v6.1.1. Use this installation as the baseline.
   A reference v5.5.2 SDK checkout under `/private/tmp` is no longer needed for
   development. User identifies the Feather serial port with a USB data cable.
2. **Make configuration reproducible:** explicitly load the ignored local defaults
   file from CMake, add a placeholder-only example, document menuconfig overrides,
   and remove reliance on a valid Lambda URL for this milestone. The user enters
   hotspot credentials locally; do not request passwords in chat.
3. **Implement connection management:** extract `wifi_manager`, validate missing
   credentials, initialize UI/input before connecting, clear the connected bit on
   disconnect, log disconnect reasons and retry indefinitely with capped backoff.
   Use actual IP acquisition as the ready signal and report loss of IP readiness.
4. **Provide an observable Wi-Fi-only path:** add a temporary build-time diagnostic
   option that skips Lambda polling and shows connecting/connected/retrying state
   plus IP address. Correct D2 to GPIO2 active-high with debounce; make a press
   provide visible feedback even while disconnected. Keep diagnostic UI separate
   from the final three-mode layouts.
5. **Build and review:** run the ESP-IDF build, fix compilation/configuration
   issues, and document exact flash/monitor commands. Report build results
   separately from checks that still require the physical board.
6. **Joint test checkpoint:** provide commands for the user to flash and monitor;
   review their serial output and observations of the display. Diagnose each network stage separately;
   a Wi-Fi connection does not by itself prove internet or ESPN connectivity.

Joint test sequence:

| Test | Expected outcome |
|---|---|
| Start with hotspot on | Device authenticates, obtains IP, shows connected |
| Press D2 while connecting/connected | One visible response per press; no freeze |
| Turn hotspot off | Device clears ready state, shows retrying, logs reason |
| Turn hotspot back on | Device reconnects and obtains IP without resetting |
| Boot with hotspot off, then enable it | UI remains usable; connection eventually succeeds |
| Temporarily configure incorrect password | Useful diagnostic, no crash or permanent stop |
| Restore credentials and reboot | Connects successfully again |

Start with a 2.4 GHz phone hotspot. Confirm phone type during setup; use iPhone
Maximize Compatibility or Android's 2.4 GHz setting where applicable. Do not add
eduroam to this first test cycle.

Pass condition: connection, disconnection, recovery and offline startup verified
on the actual Feather, with responsive input. Record observed results in this plan.
Pause at this checkpoint to review hardware results together before proceeding to
the full ESPN integration. DNS, SNTP and a small certificate-verified ESPN HTTPS
request are the next network smoke checks; full schedule parsing is phase 2.

Current progress:

- [x] Draft `wifi_manager` using ESP-IDF station/IP events, capped reconnect delay,
  connection timeout and disconnect reason logging.
- [x] Draft default diagnostic TFT view and debounced active-high D2 press counter.
- [x] Start UI/input before connection; skip Lambda polling in diagnostic builds.
- [x] Explicit local configuration defaults loading and credential example file.
- [x] User installed ESP-IDF v6.1.1; activation and version verified.
- [x] Diagnostic build passes for ESP32-S3 with resolved locked dependencies
  (ESP-IDF v6.1.1, LVGL 9.5.0, esp_lvgl_port 2.7.2). Binary 466,496 bytes;
  approximately 70% of app partition remains free. Credentials were left empty;
  user must enter them locally and rebuild before connection testing.
- [x] User built/flashed firmware and confirmed display/button behavior.
- [x] User confirmed hotspot loss retries indefinitely and reconnects when restored;
  reports the hotspot/offline-start/button checks behave as expected.

### Network checkpoint: SNTP, DNS and ESPN HTTPS

- [x] Add an independent network worker; UI/input never waits on network calls.
- [x] Synchronize time using `pool.ntp.org` before certificate validation; configure
  Eastern/DST formatting and show the local clock after success.
- [x] Let ESP-IDF's HTTP client resolve DNS, then perform an HTTPS GET with its trusted
  certificate bundle. Require HTTP 200, complete response and JSON team ID 364.
- [x] Use the small core team endpoint (measured HTTP 200 / 5,536 bytes on the Mac),
  bounded 12 KB response storage, explicit oversize/error handling and cleanup.
  This is a connectivity test, not schedule parsing or the final configurable team client.
- [x] Show stages/errors on TFT and detailed serial logs. Recheck every 60 seconds
  after success, retry after 30 seconds on failure, and recheck after Wi-Fi recovery.
- [x] Revised ESP-IDF v6.1.1 build passes: binary 0x12bb70 bytes; 20% app partition free.
- [x] User flashed initial network diagnostic: Wi-Fi, SNTP and DNS succeeded.
  TLS failed with PSA -141, defined by the SDK as insufficient runtime memory.
- [x] Reviewed official HTTP client, SNTP, station and SPI LCD examples against
  installed v6.1.1. Removed duplicate DNS preflight, deprecated PMF capability
  assignment and special-case SSID rejection. Kept retry worker for bounded
  reconnect delay and DHCP timeout, beyond the station example's finite retries.
- [x] Reduce two RGB565 draw buffers from full-screen to 20-row strips:
  129,600 -> 19,200 bytes (110,400 bytes saved). Add pre-HTTPS internal heap stats.
  This follows the official SPI LCD partial-rendering example, with no PSRAM
  requirement for this small connectivity test. Keep certificate verification on.
- [x] User confirmed revised small HTTPS probe and JSON work on the board.

### Direct ESPN data checkpoint

- [x] Add `espn_data` for normalized records, selection, UTC/Eastern formatting and
  polling/cooldown policy, and `espn_client` for bounded verified HTTPS/PSRAM parsing.
- [x] Keep the existing network worker; run the small probe once, then actual
  match discovery/polling. Do not add another network task or block LVGL/input.
- [x] Add menuconfig team ID and live poll seconds (10–300, default 30).
- [x] Enable Quad PSRAM at 40 MHz. Explicitly allocate ESPN bodies and cJSON trees
  there; keep ordinary malloc/TLS internal. Cap bodies at 512 KiB (schedules) /
  96 KiB (event) and cJSON allocations at 1 MiB, freeing each tree before the next fetch.
- [x] Verified compact endpoint: `.../soccer/{league}/scoreboard/{eventId}` returned
  9,524 bytes for event 401915292, versus 448,822 bytes for the full summary.
- [x] Select live or latest completed independently of next fixture; honor
  homeAway, varying score shapes, timeValid and postponed/cancelled status. Check
  one previous season when current-season results are empty. Preserve last-good
  snapshots on errors and log both matches, kickoff times, memory and next delay.
- [x] Host tests with ASan/UBSan pass, including both captured schedules and a
  focused event; cover unordered/duplicate events, empty/missing fields, score
  formats, postponed games, DST/date rollover and polling/cooldown boundaries.
- [x] User flashed and confirmed: 2 MB PSRAM detection and startup memory test;
  HTTP 200 for both schedules (226,322 / 287,643 bytes); 55 parsed events;
  current/recent 401915292 (BRU 0–3 LIV) and next 401879229 (EVE–LIV);
  Eastern kickoff formatting, one-hour delay and responsive D2.
- [x] Measured JSON peaks: 742,648 / 934,032 bytes. After refresh, PSRAM free returns
  to 2,074,968 bytes, internal free=173,028 bytes, JSON retained=0.
- [ ] On-device live transition/interval, schedule-request failure recovery,
  throttling handling and longer-running memory stability tests.

### Display checkpoint

- [x] `football_ui` renders Anfield, Classic and Upcoming using normalized snapshots.
  Startup is Anfield. D2 changes the view immediately without any HTTP request.
- [x] Anfield uses the photo's red/white, two-row name/score/clock structure, local
  Eastern clock, ESPN match clock and name overrides for Liverpool/Manchester United.
- [x] Shared matchup view uses home/away logos and abbreviations, abbreviated month,
  day/year, 24-hour Eastern kickoff and EST/EDT. Include loading/empty/TBD/offline/stale states.
- [x] LVGL timer hides a red/white mode card with one shadow color after three seconds;
  repeated presses advance the mode and reset the timer. Existing D2 debounce remains.
- [x] Four-entry selected-team/URL logo cache, verified HTTPS and 64px CDN resizing,
  16 KiB PNG limit, pre-decode dimension checks, PSRAM-backed ARGB8888 pixels,
  abbreviation fallback and cooldowns. All HTTP runs on the existing network worker;
  decoder/publication/eviction and image detachment use the LVGL lock.
- [x] Enable bundled LVGL LodePNG, 16/20/24px fonts and standard malloc for LVGL
  instead of the fixed 64 KiB pool. No new component dependency. Explicitly handle
  bundled LodePNG's lv_draw_buf_t result and release it with lv_draw_buf_destroy.
- [x] Locally render all three modes, overlays, offline and empty states using the
  same LVGL UI source with actual resized logos. Inspect text fit/contrast; add white
  logo backings so Liverpool's red crest stays visible. Host data tests still pass.
- [x] Initial display ESP-IDF v6.1.1 build passed: binary 0x1477d0, 13% app partition free.
- [x] Follow-up local previews: bold uppercase Anton in Anfield, matching font sizes
  and row centers for names/scores/clocks, Classic scoreline, single-color popup shadow.
- [x] Replace Anton with user-approved Arial Narrow Bold subsets (16/20/22/24px),
  preserving the shared size/alignment and increasing Anfield outer margins to 10px.
  Font metrics confirm Liverpool/Club Brugge fit the 127px name column at 20px.
  Build and physical review of this revision are left to the user.
- [x] Correct panel RGB element order and enable RGB565 byte swapping for SPI.
- [ ] User builds and flashes these follow-up changes and verifies physical colors.
  All future firmware builds, flashing and board commands are handled by the user.
- [ ] User verifies physical layout, downloaded logos, D2 order/holds/rapid presses,
  three-second overlay timing and cached-data/offline behavior on the Feather.

The D0 connection screen provides network status during normal use. Lambda
source and the legacy polling path remain intact. Remaining work is hardware feedback and
live-transition/error-recovery validation, followed by any layout refinements.

Official references for implementation: ESP-IDF
`examples/wifi/getting_started/station` (station setup/events), `examples/wifi/scan`
(hotspot discovery diagnostics), and `examples/protocols/esp_http_client`
(later HTTPS milestone). The station example's finite retry policy needs adaptation
for a device expected to recover indefinitely.

### Remaining milestones

1. **Board/config/Wi-Fi:** modular startup, GPIO2 active-high D2, reliable local
   credentials, visible diagnostics and reconnect; flash and prove hotspot recovery.
2. **Direct ESPN:** normalized model, PSRAM/HTTPS, schedule discovery and current/
   recent/next selection. Verify lightweight live endpoint and save representative
   fixtures. Device works with no Lambda URL or AWS credentials.
3. **Three screens:** correct red two-row scoreboard, shared matchup/date layouts,
   Eastern DST conversion, explicit empty/loading/stale states, immediate D2 cycle.
4. **Real logos:** bounded PNG cache, graceful missing-logo fallback, measured
   heap/PSRAM use and safe repeated image changes.
5. **Verification/documentation:** meaningful host tests for unordered events,
   live/latest/next selection, alternate score shapes, postponed fixtures, missing
   fields, malformed/oversized data, season boundaries, UTC date rollover and DST.
   ESP-IDF build plus board tests for all three modes, button bounce/holds,
   reconnects, HTTP failures and a long-running memory check.

Update README with build/flash/monitor and hotspot instructions. Preserve all
Lambda source. Restrict the existing deployment workflow to Lambda-path changes
and/or manual dispatch so firmware pushes do not unnecessarily deploy to AWS.
No OTA, battery dimming, phone provisioning UI, audio playback or extra button
actions in this pass.

## References

- Adafruit board/pin/button behavior:
  https://learn.adafruit.com/esp32-s3-reverse-tft-feather/pinouts
- ESP-IDF HTTP client and certificate-bundle configuration:
  https://docs.espressif.com/projects/esp-idf/en/stable/esp32s3/api-reference/protocols/esp_http_client.html
- ESPN URLs above were inspected directly; finalize live endpoint and rollover
  behavior against real responses during implementation.
