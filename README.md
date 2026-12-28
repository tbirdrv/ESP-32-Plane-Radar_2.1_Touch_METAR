# Plane Radar

[![Build](https://github.com/tbirdrv/ESP-32-Plane-Radar_2.1_Touch_METAR/actions/workflows/build.yml/badge.svg)](https://github.com/tbirdrv/ESP-32-Plane-Radar_2.1_Touch_METAR/actions/workflows/build.yml)
[![Prerelease](https://img.shields.io/github/v/release/tbirdrv/ESP-32-Plane-Radar_2.1_Touch_METAR?include_prereleases&label=prerelease)](https://github.com/tbirdrv/ESP-32-Plane-Radar_2.1_Touch_METAR/releases/tag/nightly-main)

<img width="800" height="450" alt="plane-radar" src="https://github.com/user-attachments/assets/716d0992-dab8-47ba-8f1a-2aec7f607419" />

**Firmware:** [Releases](https://github.com/tbirdrv/ESP-32-Plane-Radar_2.1_Touch_METAR/releases)

**Repository:** [github.com/tbirdrv/ESP-32-Plane-Radar_2.1_Touch_METAR](https://github.com/tbirdrv/ESP-32-Plane-Radar_2.1_Touch_METAR)

Firmware for a **Waveshare ESP32-S3-Touch-LCD-2.1** board with a **480×480 round display**. Shows a circular **ADS-B radar** around your configured location, with **WiFiManager** for first-time setup.

## What it does

1. **Wi‑Fi setup** (if needed) — captive portal on AP **`PlaneRadar-Setup`**
2. **Radar** — live aircraft from [adsb.fi](https://opendata.adsb.fi/) on a sonar-style grid
3. **History** — up-to-30-day flight-session log in the web portal
4. **METAR display** — rotate through selected airport observations, or alternate them with radar

After Wi‑Fi is saved, the device reconnects automatically; the radar runs in the main loop with speed-adaptive ADS-B updates.

Departure/destination lookup uses cached routes and AirLabs. Confirmed routes have a white callsign underline; emergency underlines remain red. History from earlier firmware remains readable, but retired-provider routes are hidden without rewriting stored flight records. Route data is not for navigation or safety-critical use.

Radar labels try to avoid covering aircraft symbols and keep a visible space between aircraft type and speed. Dense traffic can still force label overlaps.

Configure METARs at `/metar` in the device portal: enter a reference ICAO airport, choose from the 30 nearest METAR stations or add any METAR-capable airport by ICAO, and select up to 20 airports. The device combines Iowa Environmental Mesonet (IEM) high-frequency, routine, and special ASOS reports with AviationWeather.gov reports, keeping the newest observation per airport; AviationWeather.gov fills gaps when IEM has no report. IEM's high-frequency data is limited to supported U.S. stations. METAR dwell is configurable from 3–30 seconds; radar dwell is 5–300 seconds. Automatic METAR fetches and failed-request retries wait at least five minutes. Saving settings and using the manual refresh button explicitly request an immediate update; if a request is already in progress, one follow-up is queued. Manual refresh shows a report counter and completion result. The portal lists each received raw METAR with its receipt time for the most recent 15 minutes; this bounded history is held in RAM and clears on reboot. On the round display, tap RADAR to temporarily center the radar on the current METAR station for the configured radar dwell, then return to the METAR cycle. Lower-edge controls also pause/resume, advance to the next airport, and open the display-mode menu.

The METAR screen shows flight category, wind, clouds, visibility, temperature/dew point, altimeter, decoded present weather, runway directions, and local/observation times; raw METAR text is omitted for readability. Reports older than 15 minutes retain their values with a stale warning; invalid fields are suppressed and identified with a red warning. Local time uses the existing approximate location-based timezone estimate. Runway directions are approximate, derived from bundled runway alignment data, and unavailable for airports outside that dataset; they are not operational runway recommendations.

On a METAR page, tap **WX** at 9 o'clock for that station's three-day Open-Meteo forecast, or **TAF** at 3 o'clock for a decoded AviationWeather.gov TAF summary. If the station has no current TAF, the device searches nearby TAF stations within 25 miles, in distance order, and labels the actual TAF station and its distance. No nearby TAF is shown if no current report is found. TAF periods use UTC and can be stepped through with PREV and NEXT. These summaries omit some TAF details; consult the official full TAF for operational use. Tap BACK to return; the pages also close after 30 seconds. Forecasts and TAFs are loaded when opened, cached in PSRAM, and refreshed hourly thereafter while a METAR page is visible. The cache is cleared on reboot and holds at most 40 airport/product pairs, evicting the least recently used. Requests share the existing METAR background worker; an already-running request may finish after leaving the page. A refresh due while radar is visible waits until a METAR page is visible.

Weather requests may show a memory warning when there is insufficient free or contiguous internal RAM; try again later. METAR report and history buffers use PSRAM when available. The weather TLS safeguard remains in place; builds with `PLANE_RADAR_DEBUG_SERIAL=1` log internal-heap measurements around TAF requests. Reboot-log stack headroom is reported in bytes, including corrected readings from older entries. Current task high-water marks are available at `/api/system/stack-stats` (zero means the task was not found). The loop task has a 12 KB stack to provide additional headroom over the previous 8 KB allocation.

## Changelog

### V2026.12.27.2 - 2026-12-27

**Flip clock and display**

- Enlarge the flip-clock digits with anti-aliased artwork and an adjustable digit color on `/radar`
- Show mini month/day tiles, center and flash the alarm message, and spin the time digits when the clock is tapped
- Enlarge the update-available, installing, and installed screens
- Favor shorter aircraft-tag leader lines; cached placements may still shift between five-second refreshes

**Memory and diagnostics**

- Move METAR report and history buffers to PSRAM when available and keep the airport-weather TLS memory safeguard
- Explain insufficient internal memory on the TAF and forecast screens
- Correct current and historical stack-headroom reporting, increase the loop task stack, and expose live stack readings at `/api/system/stack-stats`
- Use the `Vyyyy.mm.dd.v` release version format

### v2026-12.27.1 - 2026-12-27

**Nearby airports and runways**

- Show nearby U.S. airports and runways using FAA data, fetching only the selected area and caching it across restarts
- Add `/radar` filters for private airports, heliports, seaplane bases, and airports with only non-hard runways, including grass, dirt, and gravel
- Hide unassociated runways and airports with unconfirmed surface classification; keep identified airports eligible when only access is unknown
- Use smaller green airport labels, avoid overlap with runways and other labels, and suppress duplicate center-location labels
- Retry failed airport lookups after 15, 30, then 60 seconds; retain cached data on lookup failures

### v2026-12.26.1 - 2026-12-26

**Clock and display**

- Added the Retro flip clock with animated hour and minute tiles, a blinking colon, optional rolling seconds dial, and enabled alarm time; choose it on `/radar` or from the touch menu and swipe cycle
- Added a shared **Show seconds** setting for the flip clock and retained the analog sweep-hand behavior; the alarm can be muted or stopped with the existing touch controls
- Fixed clock settings layout on narrow screens and corrected the digital clock description

**ADS-B and flight history**

- Pause ADS-B polling in Clock Only mode while continuing to poll in Auto, including its user-selected clock window
- Adapt polling to aircraft speed, honor valid HTTP 429 retry delays, and show stale snapshot age when expected updates fail
- Improve aircraft tag spacing and route-cache handling, and preserve compatibility with older flight-history records while hiding retired-provider routes
- Refreshed the airport and runway dataset

### v2026-12.10.1 - 2026-12-10

**Airport weather pages**

- Added three-day airport forecasts and decoded TAF summaries with labeled nearby-station fallback
- Added larger WX and TAF buttons and readable detail-page layouts on the round display
- Refresh METARs every five minutes and opened weather products hourly while a METAR page is visible

### v2026-12.2.7 - 2026-12-02

**METAR station name recovery**

- Restore city and state labels for METAR reports that only provide an airport identifier

### v2026-12.2.6 - 2026-12-02

**Radar tag placement and refresh tuning**

- Improved aircraft tag deconfliction, keeping tags within the display boundary and prioritizing separation from other tags
- Increased ADS-B polling cadence for faster aircraft and capped the slower-traffic interval at five seconds
- Poll METAR data only while a METAR page is being rendered

### v2026.11.27.2 - 2026-11-27

**Crash diagnosis and shared I/O safeguards**

- Extended the LittleFS/TLS serialization guard to every outbound HTTPS client, including runway lookups, weather requests, airport metadata, and OTA downloads; also guarded remaining web-filesystem and runway-cache operations that could overlap background tasks
- The ESP-IDF build already writes ELF core dumps to the reserved flash partition; reboot entries and the Device page expose dump status and panic details when ESP-IDF can recover them. The raw dump remains available from `/api/core-dump` if needed.
- Reboot breadcrumbs now retain internal heap/fragmentation, Wi-Fi status/RSSI, and loop/worker-task stack headroom from the previous heartbeat
- Release builds preserve the matching versioned ELF under `.pio/build/<environment>/` so downloaded dumps can be symbolized later

To decode a downloaded `plane-radar-coredump.bin`, use the matching versioned ELF and ESP-IDF's `espcoredump.py`:

```text
espcoredump.py --chip esp32s3 info_corefile -c plane-radar-coredump.bin -t raw .pio/build/s3touch/firmware-2026.11.27.2.elf
```

The current coredump partition is 64 KB. `/api/core-dump/status` reports whether a valid dump fits; a new panic replaces the previous dump.

### v2026.11.19.1 - 2026-11-19

**Flight history storage safeguards**

- Flight history now prunes the oldest daily files when its usage exceeds 75% of the persistent-data partition, checking capacity hourly while retaining the 30-day age limit when space allows
- Before an old session file is removed, its callsign route, DEP/DEST, and last-seen timestamp are preserved in the bounded persistent route cache
- Fixed the Clear History action to normalize directory-entry paths before removing files

**Radar aircraft tags**

- Aircraft tags now show ground speed beside the aircraft type, with speed colored from cool blue through cyan, green, and yellow to hot red

### v2026.09.14.1 - 2026-09-14

**Persistent-data partition never formats itself on a fresh device**

- Root-caused reports of flight history (and runway cache / reboot log) never recording on a freshly flashed device: the `/data` LittleFS partition introduced by the v2.1.13 partition-table split has no equivalent of the `uploadfs` step that pre-populates the web-assets partition, so a blank/never-formatted `/data` partition permanently failed to mount and silently disabled all persistent storage
- `persistentStorageBegin()` now mounts with `formatOnFail=true`, matching the standard first-boot LittleFS pattern; this only formats when the mount genuinely fails (i.e. there was no readable data to lose) and never touches an already-mounted, working filesystem

### v2026.09.08.1 - 2026-09-08

**Merged release image filesystem fix**

- Fixed the browser-flashable merged image so the web portal LittleFS image is written to the mounted web-assets partition at `0xA10000`; the previous merged image incorrectly placed it at `0x610000`, which is the preserved `/data` partition used for flight history, route cache, runway cache, and reboot logs
- Clarified that `0x610000` is the persistent `/data` LittleFS partition and `0xA10000` is the web UI LittleFS partition, so future release work keeps stored device data separate from portal asset updates
- Updated flashing guidance to use an offset-capable Web Serial flasher for merged images at `0x0`, and to treat a plain `Not found` portal response as evidence that the web UI filesystem was not written to the mounted partition
- Added a browser-only recovery path for devices that cannot reach the portal OTA page: flash `littlefs.bin` at `0xA10000`, and optionally `app.bin` at `0x10000`, instead of flashing the full merged image

### v2026.09.06.1 - 2026-09-06

**Swipe navigation overhaul + always-on ADS-B tracking**

- Swiping to a clock/briefing/locations screen is now a temporary render override instead of overwriting the saved display mode, so an explicit **Radar Only** (or **Clock Only**) setting can never be silently changed by a swipe; after 15 s of inactivity on a swiped-to screen, the display auto-reverts to the configured mode
- Removed the ADS-B fetch pause that used to apply while a clock screen was shown — flights are now tracked and logged continuously regardless of which screen is on-screen
- Fixed the swipe cycle (Radar → Briefing → Locations → Analog clock → Digital clock → Radar) so both swipe directions traverse the full circle back to the start screen instead of getting stuck or skipping screens
- Fixed a tap/swipe race where starting a swipe on top of an aircraft (or on the Briefing/Locations screens, which close on any tap) could be misread as a tap, opening the aircraft detail panel or bouncing the screen back before the swipe completed

**Locations screen rework**

- The Locations picker now only lists configured (non-empty) saved-location slots instead of all 10, so rows are larger and easier to tap; shows "No saved locations" when none are set
- Selecting a new location now always returns to the radar screen (even if a clock screen was showing) and briefly banners the new location's name near the top of the screen for 10 s

**Flight history location field**

- Flight history records now capture which saved location was active when each flight session started; shown as a new **Location** column on the Flight History portal page

**Persistent location label**

- The active saved location's name is now shown in a small font just above the center dot on the radar screen at all times

### v2026.09.04.3 - 2026-09-04

**Locations page polish**

- "Refresh runways" (and saving a new location) now bypasses the 60s inter-request throttle so the lookup fires immediately instead of showing "pending" for up to a minute
- Failed/empty runway lookups now show a specific reason (e.g. `http 503`, `parse error`, `no runways found nearby`, `wifi disconnected`) next to the status on the Locations page instead of just "error"

### v2026.09.04.2 - 2026-09-04

**Crash-loop fix, part 2**

- The v2026.09.04.1 LittleFS-access mutex did not fully fix the crash: a fresh serial capture showed the same `assert failed: lfs_file_close ... lfs_mlist_isopen` firing from `WiFiClientSecure::stop()` inside `HTTPClient`'s destructor, called from the ADS-B fetch task's `fetchUpdate()` — a torn-down TLS socket file descriptor colliding with a LittleFS file descriptor opened elsewhere
- Extended `services::PersistentStorageLock` to also cover the full lifetime of every `WiFiClientSecure`/`HTTPClient` request in the ADS-B fetch task (main poll + ADSBdb route lookup), so a socket teardown can never race a LittleFS file open and reuse its file descriptor

### v2026.09.04.1 - 2026-09-04

**Crash-loop fix**

- Root-caused intermittent `panic`/`other_watchdog` reboots to a LittleFS internal assertion (`assert failed: lfs_file_close ... lfs_mlist_isopen`) caused by the ADS-B fetch task (core 0) and main loop (core 1) concurrently touching the shared `/data` LittleFS partition with no synchronization
- Added a recursive-mutex guard (`services::PersistentStorageLock`) around every file operation on that partition (route cache, flight history, runway cache, reboot log) to serialize access across tasks
- Fixed several reboot-log NVS keys that silently failed to persist because they exceeded the 15-character NVS key-name limit (`last_seen_uptime`, `last_phase_uptime`, `last_reset_reason`), so previous-run uptime/phase fields in `/api/reboot-log` now report real values
- Fixed AviationWeather airport elevations for METAR-reporting stations (e.g. KTDZ): `stationinfo` reports elevation in meters for METAR stations but in feet for non-METAR fields, so unit conversion now depends on `siteType`

### v2.1.14 - 2026-09-03

**Reboot diagnostics**

- Added a rolling reboot log at `/api/reboot-log` so watchdogs, panics, brownouts, software restarts, and power-on resets can be reviewed after the device comes back online
- Reboot entries record reset reason, sequence number, firmware version, heap-at-boot, planned restart markers, NTP-safe timestamps, and previous-run breadcrumbs
- Added adaptive early heartbeat logging plus boot/runtime phase breadcrumbs to help identify short watchdog resets without flooding storage
- Added a collapsible **Reboot Log** panel on the Device page with a direct raw JSON link for analysis

**Device and portal polish**

- Moved the Device page collapsible sections to the bottom: Reboot Log, ADS-B Troubleshooting, Firmware Update, and Filesystem Update
- Improved Saved Locations error messages so airport lookup failures explain the problem instead of showing raw `HTTP 400`
- Added Google Maps and SkyVector links to each saved location using its saved latitude/longitude
- Fixed AviationWeather airport elevations being treated as meters; saved locations now keep station elevations in feet, so fields like `1G0` save as 673 ft instead of 2208 ft

### v2.1.13 - 2026-09-01

**Display jitter fix**

- Traced intermittent whole-screen jitter to flash writes stalling the SPI bus shared with PSRAM: the RGB panel's DMA streams the framebuffer out of PSRAM continuously, and any flash write suspends the external-memory cache chip-wide (see [ESP-FAQ §13](https://docs.espressif.com/projects/esp-faq/en/latest/software-framework/peripherals/lcd.html))
- Flight history records are now buffered in RAM and flushed in batches (every 60 s, when the buffer fills, or when the portal reads history), using one file handle per day file instead of one open/append/close per record
- Route cache CSV lines are likewise batched; the in-RAM route lookup table still updates immediately, so displayed routes are unaffected
- Net effect: dozens of flash writes per hour reduced to roughly one per minute per writer

**Runway data from the built-in database**

- Runway lookups now check the bundled airport database first and only fall back to the Overpass API for airports that aren't in it
- Fixes large airports such as KLAX and KDTW showing a runway error because every lookup went to the rate-limited Overpass API
- Existing error-state locations retry on boot and resolve instantly with no network call

**Airport identifier lookup**

- Accepts **3-character FAA identifiers** (for example `1G0`) in addition to 4-character ICAO codes; previously anything other than exactly 4 characters was rejected
- Added helper text on the Locations page explaining that entering an identifier auto-fills latitude, longitude, and elevation and then loads runways
- Added a link from the Location section of the Configure Radar page to the Locations page, so users know there's an easier path than typing coordinates

**Portal and on-screen tweaks**

- The ADS-B feed notice now appears only for real HTTP/transport errors; an empty response (no aircraft in range, or a small range selected) no longer shows a warning
- Added a collapsible **?** help panel to the AirLabs API key section explaining why a key is needed and how to get a free one
- Moved the "Show clock at each minute for (sec)" setting directly under the Auto radio button, indented, with a compact input, since it only applies to Auto mode
- Moved the METAR observation timestamp up on the briefing screen so it is no longer clipped by the round bezel

### v2.1.12 - 2026-08-27

**Departure/Destination lookups re-enabled**

- Re-enabled live D/D route lookups (`kEnableRouteLookups`), which had been left disabled at compile time
- Confirmed squawk 1200 (VFR/no flight plan) aircraft are excluded from cache, history, and live route lookups
- Added **DEP**/**DEST** as sort options on the Flight History portal page

**OTA and filesystem overhaul**

- Simplified the Wi‑Fi firmware upload endpoint to app-image-only (rejects merged/factory images) to fix an `Error (4)` (out-of-space) failure and display corruption caused by the old merged-image extraction path
- Added a separate **Filesystem Update (Wi‑Fi OTA)** upload control/endpoint for `littlefs.bin`, independent from firmware uploads
- Right-sized the LittleFS partition from ~9.86 MB down to 2 MB (actual usage is under 100 KB) so filesystem writes no longer force a slow, blocking full-partition erase
- **Requires a full USB reflash** (not just OTA) for the new partition table to take effect

**Digital clock**

- Added **ALARM** and **NIGHT** time rows below sunrise/sunset on the digital clock, same font size, shown only when each feature is enabled
- Enlarged the digital clock's time display
- Fixed saving Alarm/Night Mode (or any other) settings on the portal forcing an immediate switch to the clock screen; the current screen (radar or clock) is now preserved unless the Auto/Clock/Radar mode itself was changed

### v2.1.11 - 2026-08-26

**Departure/Destination lookup reliability and quota control**

- Replaced live D/D provider fallback logic with **AirLabs-only** live route lookups (removed adsbdb live-query path)
- Added strict **monthly AirLabs request budget enforcement** (1000/month, persisted in NVS)
- Added automatic monthly counter rollover and quota-exhausted backoff caching to prevent overrun and retry spam

**Route lookup efficiency**

- Added **history-by-callsign pre-lookup** before live API calls
- Live lookup order now prioritizes local data first: RAM cache, persistent route cache, and 30-day history; AirLabs is queried only when needed

**Flight history improvements**

- Flight history records now persist **DEP/DEST ICAO** per session
- History loader now supports both legacy and new record formats for backward compatibility
- History API now returns dep/dest, and the History page displays new **DEP** and **DEST** columns

### v2.1.10 - 2026-08-26

**OTA and update flow**

- Added one-click OTA support for both standard app images and merged images from the same upload control
- Merged OTA uploads now apply both firmware and LittleFS in one pass (app payload from `0x10000`, filesystem payload from `0x610000`)
- OTA upload status now reports whether the upload included filesystem content

**Data durability across filesystem updates**

- Added route-cache backup/restore during merged OTA updates so `/route_dd_cache.csv` survives filesystem replacement
- Persistent route cache remains 30-day retention and now restores automatically if missing after update

**Route lookup and provider readiness**

- Added callsign-based persistent departure/destination cache checks before live lookup to reduce external route API calls
- Added per-device AirLabs API key management endpoints and Device-page controls so each device can store its own key locally
- AirLabs key is stored in on-device settings (NVS), not in firmware artifacts

**Radar detail panel**

- Aircraft detail panel continues to show `DEP/DEST` when route is confirmed; otherwise it falls back to `LAT/LON`

### v2.1.9 - 2026-08-03

**Flight history**

- Added a **Flight History** portal page with a rolling **30-day** session log
- Each saved session stores **hex, callsign, squawk, first seen, last seen, max speed, max altitude, and sighting count**
- Flight sessions are written after an aircraft has not been seen for **10 minutes**, which keeps brief reception gaps from splitting records too aggressively
- Added **search, sort, filter, pagination, storage usage display, and clear-history** controls
- History rows now render in **red** for emergency squawk codes **7500 / 7600 / 7700**

**Storage / release**

- Expanded the 16 MB flash partition layout to reserve substantially more LittleFS space for history and portal assets
- The merged release image remains compatible with **web.esphome.io** flashing at offset `0x0`

**Clock**

- Fixed the digital-face night-mode schedule so it is shown only when **Night Mode** is enabled

### v2.1.8 - 2026-07-27

**Digital clock updates**

- Added night-mode schedule label (`start-end`) on digital clock face in red
- Night-mode label moved into round-display safe area and centered
- Night-mode label size reduced so it does not conflict with alarm and status messaging

### v2.1.7 - 2026-07-16

**Clock and mode updates**

- Added dedicated **Digital Clock** mode with large `HH:MM:SS` display
- Added **Analog vs Digital** clock style selection in Radar Settings
- Added **12/24-hour** option for digital clock (24-hour is digital-only)
- Added digital alarm-time readout (`HH:MM`) centered under the main digital time when alarm is enabled
- Alarm readout now follows the selected 12/24-hour format

**Display mode menu (on-device)**

- Mode picker now includes **DIGITAL CLOCK** as a separate choice
- Mode rows relabeled to **AUTO / ANALOG CLOCK / DIGITAL CLOCK / RADAR ONLY / SETTINGS**
- Removed `ADSB X.XX MB/hr` line from the mode screen to make room for the extra row

**Portal UX**

- Digital clock selection changed from checkbox to exclusive radio choice
- `Use 24-hour format` is now enabled only when Digital clock style is selected

### v2.1.6 — 2026-07-10

**Touch / performance**

- ADS-B fetch task moved off the UI-heavy core to improve touch responsiveness
- Main loop yield delay shortened to keep tap handling snappier under load
- Center-circle taps now still open aircraft detail pages instead of being eaten by range hold detection

**Device page**

- Live dual-core CPU graph added with per-core load history
- Repository URL and attribution text added to the Device info section
- Repo URL kept on one line for cleaner display

### v2.1.4 — 2026-07-09

**Emergency aircraft (squawk 7500 / 7600 / 7700)**

- Aircraft symbol (heading triangle + speed vector) now stays **solid red** at all times — only the data tag blinks, so the target is always visible
- Tag blinks at **~3 Hz** with 73 % on-time (was 50 % duty-cycle on/off which blanked the symbol)
- Emergency symbol and tag are **25 % larger** than standard aircraft
- **Buzzer alert** — the hardware buzzer pulses in sync with the blink frequency while any emergency aircraft is on-screen
- Buzzer can be toggled on/off in **Radar Settings → Additional Settings** (saved to flash)
- The display redraws at ~60 ms cadence while an emergency is active so the blink is always visible regardless of ADS-B poll interval

**Emergency test (Device page)**

- The **Emergency Test** fieldset on `/device` now explains the blinking behavior and links directly to the Radar Settings page for the buzzer toggle

**Device / Geek Stats page**

- **Battery voltage** — corrected scale factor to match Waveshare demo (3.0 × multiplier + 0.9945 offset); now reads correctly (~4.2 V on a charged cell)
- Removed all debug/diagnostic output (I2C bus scan, register dumps, RTC drift placeholder) — page now shows only: CPU load, heap, RTOS tasks, reset reason, temperature, battery, pitch/roll
- **Pitch/roll** from QMI8658C accelerometer confirmed working; values are angle-from-vertical (e.g. 70 ° ≈ 20 ° physical tilt back)

**Portal**

- Main menu button renamed from *Configure Radar* → **Radar Settings**
- Device page emergency note now links directly to Radar Settings


## Controls (BOOT, GPIO 9, active LOW)

| Action | Effect |
|--------|--------|
| **Short tap** | Cycle range preset (1 → 5 → 10 → 15 → 20 → 25 mi); saved to flash |
| **Double tap** | Show the current IP address screen briefly so you can reach the LAN portal by IP |
| **Hold 3 s** | Clear Wi‑Fi, location, and units; reboot into setup portal |

During setup you can also hold BOOT at power-on to force a credential reset (same as the long press).

## Touch controls (screen)

| Action | Zone | Effect |
|--------|------|--------|
| **Tap aircraft / edge dot** | Anywhere target is visible | Open aircraft data/detail page |
| **Tap while detail open** | Anywhere | Close detail page and return to radar |
| **Tap flip clock** | Anywhere | Spin the time tiles like a slot machine for about five seconds |
| **Hold 500 ms** | **Center-dot area** | Change range preset (same sequence as BOOT short tap) |
| **Hold 3 s** | **Upper half** of screen | Open display mode menu (**AUTO / ANALOG CLOCK / DIGITAL CLOCK / FLIP CLOCK / RADAR ONLY / SETTINGS**) |
| **Hold 3 s** | **Lower half** of screen | Cycle brightness levels |
| **Swipe left / right** | Anywhere | Cycle Radar → Briefing (METAR) → Locations → Analog clock → Digital clock → Flip clock → back to Radar (both directions travel the full circle) |
| **Swipe up / down** | Digital clock screen | Toggle current conditions / 3-day forecast |
| **Tap while alarm is sounding** | Upper / lower half | Mute / stop the alarm |

Notes:

- Hold progress bars appear after ~500 ms and continue to 3 s.
- Hold gestures no longer block normal tap selection before hold triggers.
- Detail page auto-return is 10 s after opening.
- After each range change, the range label briefly flashes white for visual feedback.
- Swiping to another screen is temporary: it never changes your saved display mode, and auto-reverts back to it after 15 s of inactivity.
- ADS-B polling pauses in Clock Only mode, but continues in Auto even while its clock is visible. Night mode and the Wi-Fi setup portal also pause polling; an in-progress request may finish.

## Wi‑Fi setup portal

**First-time setup** (no saved Wi‑Fi):

1. Connect to **`PlaneRadar-Setup`**
2. Open **`http://plane-radar.local`** (preferred) or **`http://192.168.4.1`** — both are shown on the yellow setup screen; captive portal may open automatically
3. Set home Wi‑Fi, then save

**Reconfigure anytime** (after the device is on your network):

1. Open **`http://plane-radar.local`** or **`http://<device-ip>`** (e.g. from your router or serial log at boot)
2. Change device settings on the LAN config pages; save

**Flight History**

- Open **`/history`** from the main portal menu to browse saved flight sessions
- Entries are **session-based**, not raw track logs: one record is written when a flight has not been seen for **10 minutes**
- The page supports **search, filter, sort, pagination, emergency highlighting, and clear-history**
- Each record also captures which saved **location** was active when the flight was first seen
- Retention is up to **30 days** in LittleFS; when history exceeds **75%** of the mounted data partition, the oldest daily files are pruned hourly to leave storage headroom
- Before an old session file is removed, its available callsign route and last-seen timestamp are preserved in the persistent route cache (up to 400 callsigns, with 30-day retention)

The setup AP page and LAN config pages expose the same core radar settings, but they are implemented separately. mDNS hostname is `plane-radar` → **plane-radar.local** (`kPortalHostname` in `config.h`). Some clients resolve `.local` slowly; use the IP if needed.

**Custom fields** (stored in NVS):

| Field | Purpose |
|-------|---------|
| **Latitude / Longitude** | Radar center and ADS-B query position (defaults in `config.h` until set) |
| **Field elevation (ft)** | Local field elevation used as the altitude color baseline |
| **Initial range** | Select one of the shipped mile presets: 1, 5, 10, 15, 20, or 25 mi |
| **Display distances in miles** | Ring scale label in **mi** instead of **km** |
| **Show airport runways** | Major-airport runway overlay on the radar (off to hide) |
| **Show aircraft on the ground** | Include aircraft reported as `ground` in ADS-B results |
| **Clock style** | Select **Analog**, **Digital**, or **Retro flip** clock rendering. The flip clock has large anti-aliased animated hour/minute flaps, a rolling seconds dial with ten-second labels, a blinking colon, mini month/day tiles, and an alarm time when enabled. The current time has no AM/PM marker; the date is hidden while the alarm touch controls are displayed. |
| **Flip clock digit color** | Choose the color of the Retro flip clock's time and date. |
| **Sweep second hand / Show seconds** | Enables the analog second-hand sweep or, for Retro flip, shows its seconds dial. The setting is shared between clock styles. |
| **Use 24-hour format** | Time format toggle for Digital and Retro flip clocks |

The embedded flip-clock digits use Noto Sans; see [font license](data/flip_clock_digits.OFL.txt). To regenerate them, install Pillow and run `python scripts/build_flip_clock_digits.py <NotoSans-Bold.ttf>` with the font version identified in that file.

After a reset, the device reboots and shows the setup screen immediately (no “Connecting” loop on stale credentials).

## Radar display

### Grid

- Dark blue background, subdued green rings and crosshairs
- White **N / S / E / W** at the bezel; range label on the **east** spoke (ring 3 = ¾ of outer radius)
- White center dot, with the active saved location's name shown above it in a small font
- Sweep hand uses the same grid-ring color (`kColorGrid`)

Layout and colors: `include/ui/radar_theme.h`.

### Range presets

| Ring 3 label | Outer radius (aircraft scale) |
|------------|-------------------------------|
| 1 mi / 1.6 km | ~2.1 km |
| 5 mi / 8.0 km | ~10.7 km |
| 10 mi / 16.1 km | ~21.5 km |
| 15 mi / 24.1 km | ~32.2 km |
| 20 mi / 32.2 km | ~42.9 km |
| 25 mi / 40.2 km | ~53.6 km |

Preset, miles/km choice, runway overlay, and ground-aircraft visibility persist across reboot (`planeradar` NVS namespace).

### Runways

- For the saved radar center, the runway overlay requests U.S. airport and runway data from FAA Aeronautical Information Services. Runways are linked using the FAA airport identifier. Temporary METAR-centered radar views use the bundled U.S. major-airport overlay instead.
- Nearby FAA results are stored in the persistent data partition. A previously fetched area is reused after reboot; increasing the range requests only the additional area and runways for newly found airports. Existing OpenStreetMap caches are preserved but not used by the FAA lookup. Failed lookups retry after 15, 30, then 60 seconds, and `/radar` shows their status. The lookup sends the configured radar coordinates to the FAA's ArcGIS service.
- `/radar` can include private airports, heliports, seaplane bases, and airports with only non-hard runways (including grass, dirt, and gravel); each is excluded by default. Unidentified airports with unknown access, airports with unconfirmed runway surfaces, and unassociated runways are hidden. Identified airports remain eligible when only access is unknown, and military airports are not excluded solely for being military.
- Teal runway lines and smaller green airport identifiers (including local identifiers such as `1G0`) are shown where the source provides them. Labels avoid runway lines, the center-location label, and one another when space permits; some may be omitted in dense areas. Airport and runway data can be incomplete or out of date and is not for navigation.
- Update the embedded list: `python3 scripts/build_large_airports.py`

### Aircraft

- **Inside the outer ring** — heading triangle, speed vector, and altitude tag color are altitude-based gradients (cooler at low altitude, warmer at high altitude)
- **Outside the ring** (still within ADS-B fetch) — small **gradient-colored dot on the screen rim** at the correct bearing (direction cue; not distance-accurate past the ring)
- **Tags** — placed toward the **center**: west (left) → tag on the **right** of the symbol; east (right) → tag on the **left**

When aircraft overlap, higher-altitude aircraft are drawn above lower-altitude aircraft.

As range decreases (or aircraft approach), targets move inward; beyond-ring dots become full symbols when they cross the outer ring.

### Detail page fields

- Callsign, type, position (lat/lon), heading, GS, BRG, altitude, vertical rate, range, squawk, and category
- `BRG` = bearing from your configured radar location to the aircraft
- Vertical trend pointers are shown where rate data is available

### ADS-B

- Source: `https://opendata.adsb.fi/api/v3/`
- Fetch radius: `ui::radar::fetchRadiusKm()` — scales with the active preset to roughly the screen edge (so rim dots have data)
- Poll interval: 2–8 s based on the fastest tracked aircraft, targeting 0.25 nautical miles of movement between polls. Missing/invalid speed limits the interval to at most 5 s; no tracked aircraft uses 10 s.
- Polling pauses in Clock Only and during night mode or Wi-Fi setup. In Auto, the user-selected clock window changes the display only; polling continues.
- Ground aircraft hidden by default (`kAdsbShowGroundAircraft`)
- Max tracked aircraft in memory: 32 (`kMaxAircraft`)
- HTTP 429 responses honor a valid `Retry-After` delay; date-form headers require a synced clock. Missing or unusable headers and other failures use exponential backoff.
- The last usable aircraft snapshot is retained on fetch failure. The radar and clock display its age as stale after 15 seconds when polling is expected; the device portal also reports the age.

### Flight history storage

- Flight history is stored in the `/data` LittleFS partition, not NVS
- Session records include `hex`, `callsign`, `squawk`, `first seen`, `last seen`, `max speed`, `max altitude`, and `sighting count`
- History capture can be compiled out with `PLANE_RADAR_ENABLE_FLIGHT_HISTORY`
- Combined merged image output is suitable for offset-capable Web Serial flashing at **0x0**

## 3D model

- Thingiverse enclosure/model: https://www.thingiverse.com/thing:7382085

## Configuration

Edit **`include/config.h`** for hardware and behavior:

| Area | Keys / notes |
|------|----------------|
| Portal | `kPortalApName`, `kPortalIp`, `kPortalHostname` / `kPortalHostUrl` (mDNS; needs `-DWM_MDNS` in `platformio.ini`) |
| Wi‑Fi timing | connect attempts, reconnect grace, portal timeout (`0` = no timeout) |
| BOOT | `kBootPin`, `kBootResetHoldMs`, `kBootTapMinMs` |
| Display SPI | pins, `kDisplayInvert`, `kDisplayRgbOrder`, `kDisplaySpiWriteHz` |
| Default location | `kDefaultRadarLat`, `kDefaultRadarLon` (until portal overrides) |
| ADS-B | Speed-adaptive polling in `services/adsb_polling.h`; `kAdsbShowGroundAircraft` |

Range presets: `include/ui/radar_range.h` (`kRangePresets`).

## Project layout

```
include/
  config.h
  hardware/
    lgfx_config.hpp
    display.h
    display_font.h
  data/
    large_airports.h
  ui/
    radar_theme.h
    radar_range.h
    radar_display.h
    runway_overlay.h
    status_screens.h
  services/
    wifi_setup.h
    radar_location.h
    adsb_client.h
data/
  ui_font.vlw              — embedded smooth UI font (Noto Sans Bold)
scripts/
  build_large_airports.py
src/
  main.cpp
  data/
    large_airports_data.cpp
  hardware/
  ui/
  services/
```

## Wiring (GC9A01 ↔ ESP32-C3 Super Mini)

| Display | ESP32-C3 |
|---------|----------|
| VCC | 3V3 |
| GND | GND |
| RST | GPIO **0** |
| CS | GPIO **1** |
| DC | GPIO **10** |
| SDA (MOSI) | GPIO **3** |
| SCL (SCLK) | GPIO **4** |
| BOOT (user) | GPIO **9** |

## Build

```bash
pio run -e s3touch -t upload
pio device monitor -b 115200
```

- PlatformIO env: **`s3touch`**
- Serial: **115200** baud

### Browser flashing with Adafruit WebSerial ESPTool

Use [Adafruit WebSerial ESPTool](https://adafruit.github.io/Adafruit_WebSerial_ESPTool/) with Chrome or Edge. It lets you choose the flash address for each `.bin` file, which is required for this project.

New / blank device:

1. Open [Adafruit WebSerial ESPTool](https://adafruit.github.io/Adafruit_WebSerial_ESPTool/).
2. Connect the board by USB and click **Connect**.
3. If needed, enter download mode: hold **BOOT**, tap **RESET**, then release **BOOT**.
4. Erase flash for a clean first install.
5. Add the merged release file and set its address to **`0x0`**:

| File | Address | Use |
|------|---------|-----|
| `plane-radar-<version>.bin` | `0x0` | Full first-time install: bootloader, partitions, app firmware, and web portal files |

Existing device where the portal works:

Use the device portal OTA page instead of browser flashing. Upload `plane-radar-<version>-app.bin` in **Firmware Update**, then upload `plane-radar-<version>-littlefs.bin` in **Filesystem Update**. This preserves the `/data` partition.

For devices that already boot but show only plain **`Not found`** in the portal, do not use the merged image just to recover the portal. Flash the split filesystem image instead:

1. Open [Adafruit WebSerial ESPTool](https://adafruit.github.io/Adafruit_WebSerial_ESPTool/).
2. Connect the board by USB.
3. Do **not** erase flash if you want to preserve any remaining saved data.
4. Add the filesystem image at **`0xA10000`**. If you also need to update firmware, add the app image at **`0x10000`** in the same flashing session.

| File | Address | Use |
|------|---------|-----|
| `plane-radar-<version>-littlefs.bin` | `0xA10000` | Restore web portal assets |
| `plane-radar-<version>-app.bin` | `0x10000` | Optional firmware-only update when the partition table is already current |

This split-file recovery path avoids writing over the preserved `/data` partition at `0x610000`. Do not use an app-only web updater for the merged image, and avoid full merged-image flashing on devices whose stored history/settings need to be preserved.

Build and copy the merged image into `release/`:

```bash
pwsh ./scripts/release.ps1 -EnvName s3touch -OutPath release/plane-radar-merged.bin
```

Skip firmware rebuild (reuse current build outputs):

```bash
pwsh ./scripts/release.ps1 -EnvName s3touch -OutPath release/plane-radar-merged.bin -NoBuild
```

PlatformIO-only path (output: `.pio/build/s3touch/firmware-merged.bin`):

```bash
pio run -e s3touch
pio run -t buildfs -e s3touch
pio run -t merge -e s3touch
```

For web flashing, select the merged file (`release/plane-radar-merged.bin`) and flash at address **0x0**. The web UI LittleFS partition is at **0xA10000**; the separate persistent data partition is at **0x610000**.

Board target for this repo: **ESP32-S3, 16MB flash**.

If this is a **first-time flash**, or you are upgrading from an older build with a **different partition layout**, erase flash first for a clean start. A normal reflash keeps saved Wi‑Fi and settings.

### CI and releases (GitHub Actions)

| Workflow | When | Output |
|----------|------|--------|
| [Build](https://github.com/tbirdrv/ESP-32-Plane-Radar_2.1_Touch_METAR/blob/main/.github/workflows/build.yml) | Push / PR to `main` | Artifact `plane-radar-s3touch` (merged + split `.bin` files, ~90 days) |
| [Prerelease](https://github.com/tbirdrv/ESP-32-Plane-Radar_2.1_Touch_METAR/blob/main/.github/workflows/prerelease.yml) | Push to `main` | Rolling prerelease asset `plane-radar-main-latest.bin` on tag `nightly-main` |
| [Release](https://github.com/tbirdrv/ESP-32-Plane-Radar_2.1_Touch_METAR/blob/main/.github/workflows/release.yml) | Git tag `V*` (e.g. `V2026.12.27.2`) | Merged, app-only, and LittleFS images, each with SHA-256 |

Latest build artifact download page: https://github.com/tbirdrv/ESP-32-Plane-Radar_2.1_Touch_METAR/actions/workflows/build.yml

To ship a version users can download:

```bash
git tag V2026.12.27.2
git push origin V2026.12.27.2
```

The release workflow builds firmware in CI and attaches merged and split images to the release. Use the merged image at **0x0** for new devices. Use the split `app.bin` and `littlefs.bin` files for existing devices or `Not found` portal recovery.

Release policy:

- Push to `main` updates the rolling prerelease (`nightly-main`, asset: `plane-radar-main-latest.bin`).
- Push tag `Vyyyy.mm.dd.v` creates a stable GitHub release (asset: `plane-radar-Vyyyy.mm.dd.v.bin`).
- Connected devices check for stable releases shortly after startup and every six hours. An available update appears on the round display and Device portal; **Install** applies both the firmware and its matching LittleFS website image, then restarts. **Skip** suppresses that version until a newer stable release is published.
- The firmware and LittleFS files are separate release assets. Both are required for the one-step device update; manual recovery uploads remain available separately in the Device portal.

## Troubleshooting

### TLS / `start_ssl_client` errors

- Symptom: serial shows `start_ssl_client: -1` and `adsb: HTTP -1`.
- Meaning: HTTPS/TLS handshake failed for that ADS-B poll.
- Typical causes: temporary Wi-Fi instability, low/fragmented heap, or remote TLS timeout.
- Notes: firmware uses short fail-fast TLS timeouts and backoff to reduce display stalls.

### Portal / AP access issues

- Connect to AP `PlaneRadar-Setup`, then browse directly to `http://192.168.4.1`.
- If `plane-radar.local` is slow/not found, use the IP address.
- If setup AP is unstable, reboot and retry with only one phone/laptop connected.
- BOOT hold (3 s) resets Wi-Fi/location/units and reopens setup mode.

### Flashing issues

- Use merged image (`firmware-merged.bin`) at address **`0x0`** in an offset-capable flasher.
- The merged release image already includes the LittleFS web files.
- If the portal shows plain `Not found`, the web UI filesystem was not written to the mounted LittleFS partition; flash `littlefs.bin` with the PlatformIO `uploadfs` target or use a corrected merged image.
- If the portal is unavailable but the device still boots, use an offset-capable web flasher to write `littlefs.bin` at **`0xA10000`**. To update firmware in the same browser session, add `app.bin` at **`0x10000`**. Avoid full merged-image flashing on devices whose stored history/settings need to be preserved.
- Erase flash before programming if this is a fresh board or the partition layout changed.
- Ensure board is in download mode (hold BOOT, tap RESET) before flashing.

## Dependencies

- [LovyanGFX](https://github.com/lovyan03/LovyanGFX)
- [WiFiManager](https://github.com/tzapu/WiFiManager)
- [ArduinoJson](https://github.com/bblanchon/ArduinoJson)
