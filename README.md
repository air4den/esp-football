# esp-football

A football scoreboard for the Adafruit ESP32-S3 Reverse TFT Feather. Firmware is
being migrated from AWS Lambda polling to direct ESPN access. The current default
build discovers current/recent and next matches directly from ESPN and logs them.
The TFT starts in Anfield mode; D2 cycles Anfield → Classic → Upcoming.
Hotspot recovery, verified HTTPS, 2 MB PSRAM and schedule discovery have passed
user testing with ESP-IDF v6.1.1. The three screens, mode overlay and logo cache
build successfully and have been rendered locally; board testing is next.
See [PLAN.md](PLAN.md).

## Build, flash and use the serial monitor

The user runs all installation, flash and serial-monitor commands and shares
feedback. No AWS credentials or Lambda URL are needed for direct ESPN networking.

ESP-IDF v6.1.1 is installed using Espressif Installation Manager. In each new
terminal, activate it with:

```sh
source ~/.espressif/tools/activate_idf_v6.1.1.sh
idf.py --version
```

This should report `ESP-IDF v6.1.1`. Use the Python environment provided by that
activation script; there is no need to install Python 3.12 or a second SDK.

### Configure the firmware with menuconfig

From the repository's `esp/` directory, run `idf.py set-target esp32s3` once
during first-time setup, before entering credentials. Running it again resets
the existing project configuration.

To enter or change settings, open the menu with ESP-IDF active in your terminal.

```sh
cd ~/Documents/Projects/esp-football/esp
idf.py menuconfig
```

Select **ESP Football Config** with the arrow keys and press **Enter**. Use
**Space** to toggle a checkbox or **Enter** to edit a text or numeric value.

| Menu option | Default | What to enter or change |
|---|---|---|
| WiFi SSID | Empty | Enter the exact network or hotspot name. |
| WiFi Password | Empty | Enter the network password. Leave empty for an open network. |
| Direct ESPN networking (disable for legacy Lambda) | On | Keep enabled to fetch matches directly from ESPN. Disable to use the legacy Lambda endpoint. |
| ESPN soccer team ID | 364 (Liverpool) | Enter the ESPN ID for the team to follow, from 1 to 99999999. |
| ESPN live match poll interval (seconds) | 30 | Choose 10–300 seconds between updates during a live match. Changing display modes with D2 does not trigger a request. |
| Lambda function URL | Placeholder URL | For legacy Lambda mode, enter your deployed function's public HTTPS URL. |

Save and exit. Changes are stored in the Git-ignored `esp/sdkconfig`. To apply
them to the board, rebuild and flash as described below. To change a setting
later, reopen `idf.py menuconfig` in `esp/`. Other saved settings, including
hotspot credentials, are preserved.

Before first-time setup, you can optionally copy `sdkconfig.defaults.local.example`
to `sdkconfig.defaults.local` in `esp/` and enter credentials locally. Existing
`sdkconfig` values take precedence over these defaults. D2 is fixed at GPIO2.

PSRAM defaults match the Feather's 2 MB Quad PSRAM at 40 MHz. For an existing
configuration, check **Component config → ESP PSRAM → Support for external,
SPI-connected RAM** is enabled, with Quad mode and the heap_caps allocator access
method. Boot should report `Found 2MB PSRAM device` and `SPI SRAM memory test OK`.
If PSRAM is unavailable, the D0 connection screen reports the problem.

On the iPhone, enable **Personal Hotspot → Allow Others to Join** and **Maximize
Compatibility** where available; keep the hotspot settings open for initial
discovery. Connect the Feather to the Mac using a USB data cable.

```sh
idf.py build
ls /dev/cu.*
```

Identify the new USB port, usually `/dev/cu.usbmodem...`. Replace `PORT` below with
that actual path:

```sh
idf.py -p PORT flash monitor
```

Flashing writes the firmware to the board and replaces its currently installed
application. The command also starts serial logs; exit the monitor with **Ctrl+]**.

To flash without opening the monitor, run `idf.py -p PORT flash`. To reconnect
to the serial logs later without reflashing, run `idf.py -p PORT monitor` from
the same `esp/` directory with ESP-IDF active.

If the board does not connect, hold **D0/BOOT**, tap **RESET**, then release D0.
List ports again and retry with the current port. Do not erase the whole flash
as a routine troubleshooting step. See the official
[build/flash instructions](https://docs.espressif.com/projects/esp-idf/en/v6.1.1/esp32s3/get-started/start-project.html).

The normal display starts with a loading message, then shows match data:

| Mode | Content |
|---|---|
| Anfield | Red background, uppercase Arial Narrow Bold with 10px side margins; names, scores and clocks share one size and aligned row centers; Eastern wall clock top-right, ESPN match clock bottom-right |
| Classic | Current/recent home and away logos/abbreviations, scoreline, original kickoff date and 24-hour Eastern time |
| Upcoming | Same matchup layout for the next scheduled fixture |

D2 cycles Anfield → Classic → Upcoming. Each press shows the mode name for two
seconds in a red card with a white border and a single-color hard pixel shadow. Another press
advances immediately and restarts the two-second timer. Holding D2 advances
only once; changing modes does not request data. LIVE/FT, OFFLINE and STALE DATA
labels distinguish cached results from current updates. Missing matches and TBD
kickoff times have explicit states.

Press D0 to toggle the connection information screen. It shows the next ESPN
poll, last successful update, ESPN and Wi-Fi status, and whether match data is
current. Times use Eastern time. D0 still enters the bootloader when held during reset.

The ST7789 uses RGB element order and byte-swapped RGB565 SPI transfers. Font
sources, licensing notes and regeneration instructions are in `esp/main/fonts/`.
The latest color, font, alignment and Classic scoreline changes have been checked
in local LVGL previews; the user handles firmware builds, flashing and board checks.

The `network-check` serial logs report synchronized time, available internal RAM,
certificate verification, HTTP status, received byte count and JSON validation.
ESP-IDF's HTTP client handles DNS; its lower-level logs identify DNS/TLS errors.
The initial probe fetches the configured team's record (Liverpool is ID 364):
`https://sports.core.api.espn.com/v2/sports/soccer/teams/364`.
A 12 KB response storage cap replaces reliance on the old Lambda's 2 KB buffer
for this test. Oversized or incomplete responses and unexpected JSON fail visibly.
The response buffer and parsed JSON are freed after each request. This raw small
team JSON is still printed once per boot. Subsequent `espn` logs print normalized
current/recent and next matches, including event/league IDs, team names, scores,
status, match clock, Eastern kickoff, logo URLs, memory and next poll delay.

Time sync waits up to 20 seconds. HTTP network timeouts are 10 seconds for the
small probe and 15 seconds for match requests. Time sync continues periodically
in the background. One worker performs all ESPN requests sequentially.

| Situation | Update policy |
|---|---|
| Live match | Configured interval, default 30 seconds; focused single-event endpoint |
| Within one hour of confirmed kickoff | Every 60 seconds; focused event endpoint |
| Fixture known, farther away | Schedules hourly; wake at start of pre-kickoff hour |
| No upcoming fixture published | Schedules every four hours |
| State transition or Wi-Fi recovery | Rediscover schedules; server cooldown still applies |
| Ordinary request/parse failures | 30 seconds, doubling up to 15 minutes |
| HTTP 429 | At least 15 minutes; honor longer `Retry-After` (seconds or HTTP date) |
| HTTP 403 | At least four hours; honor longer `Retry-After` |

Schedule bodies are limited to 512 KiB, focused match bodies to 96 KiB, and the
cJSON allocation budget to 1 MiB. Bodies and JSON use PSRAM; TLS remains in internal
RAM. Fetch/parse/free each response before fetching the next. A failed, oversized
or malformed refresh keeps the last complete snapshot and marks it stale.
These ESPN endpoints have no verified public rate allowance; the intervals reduce
request volume but cannot guarantee that ESPN will never block access.

For joint testing, flash with your existing credentials and direct ESPN enabled.
Confirm PSRAM detection, **ESPN match data OK**, and `CURRENT/RECENT`, `NEXT` and
`Next check` logs. Turn the hotspot off/on and confirm discovery resumes without
a reset and D2 stays responsive. During a live match, confirm the focused endpoint
and configured interval appear in logs. Share `network-check` / `espn` errors.

Logos download once per team/URL into a four-entry RAM cache for the selected
matches. ESPN's image service supplies 64×64 PNGs; requests are limited to 16 KiB,
and dimensions are checked before decoding. Pixel buffers live in PSRAM. White
logo backings keep red/black crests legible; abbreviations remain if a download
fails. Logo failures use cooldowns and do not invalidate match data. HTTP happens
outside the LVGL lock on the existing network worker. Eviction detaches images
under the LVGL lock before freeing their pixels.

Display board checks: verify row/clock alignment in Anfield, correct home/away
logos and kickoff times in Classic/Upcoming, two-second overlays, rapid D2
presses and holds, and offline switching with cached data. Serial `logos` messages
report successful caching or fallback errors; `Display mode` reports the selection.

The first ESPN board test reached time sync and DNS, but certificate verification
returned PSA error -141 (insufficient runtime memory). Display rendering now uses
two 20-row buffers, as in ESP-IDF's SPI LCD example, instead of two full-screen
buffers. This reduced draw-buffer RAM from 129,600 to 19,200 bytes; the user then
confirmed successful TLS and JSON on the board. Certificate verification stays on.

Latest board checkpoint: both schedules returned HTTP 200 (226,322 and 287,643
bytes); 55 events parsed. JSON peaks were 742,648 and 934,032 bytes. After cleanup,
`JSON retained=0`, PSRAM free returned to 2,074,968 bytes and internal free was
173,028 bytes. Both selected matches and the one-hour idle delay were confirmed.
Live updates and request-failure recovery still need device testing.

The **app partition** is the flash region reserved for the compiled firmware.
The current default partition table allocates 1500 KiB of the board's 4 MB flash
to the application; the rest is metadata/configuration or unallocated space.
Build output's percentage free refers to that app partition, not runtime RAM.
We can enlarge it later if firmware growth requires it.

## Host checks

After dependencies have been fetched by the ESP-IDF build, run:

```sh
make -C esp/tests test
```

This uses the project's cJSON source with AddressSanitizer/UndefinedBehaviorSanitizer
to check selection, duplicate events, score shapes, missing fields, postponed
games, UTC/Eastern/DST conversion, polling boundaries and HTTP cooldown policy.
Optional `CAPTURES` paths exercise locally saved ESPN schedule or event JSON.
Host tests do not replace on-device TLS, PSRAM, recovery or live-match checks.

## Lambda Function (`lambda-football/`)

A Go program that queries the ESPN API and returns a JSON payload with the current match state for the configured team. It is deployed as an AWS Lambda function with a public function URL.

### Run locally

```bash
cd lambda-football
go run -tags local .
```

### Deploy manually

Build for Lambda's ARM64 runtime and zip the binary:

```bash
GOOS=linux GOARCH=arm64 go build -tags lambda.norpc -o bootstrap .
zip function.zip bootstrap

aws lambda update-function-code \
  --function-name esp-football \
  --zip-file fileb://function.zip \
  --region us-east-2
```

### Deploy with the script

```bash
cd lambda-football
./deploy.sh
```

Builds, zips, deploys, and cleans up in one step. Requires the AWS CLI to be configured.

### GitHub Action

The Lambda deployment workflow is disabled and retained at `.github/workflows/deploy.yml.disabled` for reference. Pushing to `main` does not deploy it.

This requires two repository secrets to be set in GitHub:

- `AWS_ACCESS_KEY_ID`
- `AWS_SECRET_ACCESS_KEY`

The IAM user behind these credentials needs `lambda:UpdateFunctionCode` permission on the `esp-football` function.
