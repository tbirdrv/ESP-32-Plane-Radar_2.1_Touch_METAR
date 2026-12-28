#include "ui/radar_range.h"

#include "ui/flip_clock_color.h"
#include "ui/radar_theme.h"
#include "config.h"

#include <Arduino.h>
#include <Preferences.h>
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace ui::radar {

namespace {

constexpr char kPrefsNamespace[] = "planeradar";
constexpr char kPrefsRangeKey[] = "rangeIdx";
constexpr char kPrefsMilesKey[] = "useMiles";
constexpr char kPrefsRunwaysKey[] = "showRwys";
constexpr char kPrefsAirportCategoriesKey[] = "airportCats";
constexpr char kPrefsGroundKey[] = "showGnd";
constexpr char kPrefsClockWindowKey[] = "clkWinSec";
constexpr char kPrefsLanPortalKey[] = "lanPortal";
constexpr char kPrefsClockOnlyKey[] = "clockOnly";
constexpr char kPrefsRadarOnlyKey[] = "radarOnly";
constexpr char kPrefsDisplayModeKey[] = "displayMode";
constexpr char kPrefsStartupModeKey[] = "startupMode";
constexpr char kPrefsClockSweepKey[] = "clkSweep";
constexpr char kPrefsClockDigitalKey[] = "clkDigital";
constexpr char kPrefsClockFlipKey[] = "clkFlip";
constexpr char kPrefsFlipColorKey[] = "flipColor";
constexpr char kPrefsClock24hKey[] = "clk24h";
constexpr char kPrefsRadarSweepKey[] = "rSweep";
constexpr char kPrefsBuzzerKey[] = "buzzer";
constexpr char kPrefsFlightHistoryKey[] = "flightHist";
constexpr char kPrefsNightModeKey[] = "nightMode";
constexpr char kPrefsNightStartKey[] = "nmStart";
constexpr char kPrefsNightEndKey[] = "nmEnd";
constexpr char kPrefsAlarmEnabledKey[] = "alarmEnabled";
constexpr char kPrefsAlarmTimeKey[] = "alarmTime";
constexpr uint8_t kDefaultRangeIndex = 1;  // 10 km ring
constexpr uint8_t kDefaultClockMinuteWindowSec = 10;
constexpr uint8_t kMinClockMinuteWindowSec = 0;
constexpr uint8_t kMaxClockMinuteWindowSec = 59;
constexpr bool kDefaultLanPortalEnabled = true;
constexpr bool kDefaultClockOnlyEnabled = false;
constexpr bool kDefaultRadarOnlyEnabled = false;
constexpr bool kDefaultStartupModeEnabled = true;
constexpr bool kDefaultClockSecondSweepEnabled = true;
constexpr bool kDefaultClockDigitalEnabled = false;
constexpr bool kDefaultClockUse24Hour = true;
constexpr bool kDefaultRadarSweepEnabled = true;
constexpr bool kDefaultBuzzerEnabled = true;
constexpr bool kDefaultFlightHistoryEnabled = true;
constexpr bool kDefaultNightModeEnabled = false;
constexpr bool kDefaultAlarmEnabled = false;
constexpr unsigned long kAlarmMuteDurationMs = 2UL * 60UL * 1000UL;  // 2 minutes (test)
constexpr float kKmPerMile = 1.609344f;

Preferences s_prefs;
uint8_t s_range_index = kDefaultRangeIndex;
bool s_use_miles = true;
bool s_show_runways = true;
uint8_t s_airport_category_mask = 0;
bool s_show_ground_aircraft = config::kAdsbShowGroundAircraft;
uint8_t s_clock_minute_window_sec = kDefaultClockMinuteWindowSec;
bool s_lan_portal_enabled = kDefaultLanPortalEnabled;
std::atomic<bool> s_clock_only_enabled{kDefaultClockOnlyEnabled};
bool s_radar_only_enabled = kDefaultRadarOnlyEnabled;
bool s_startup_mode_enabled = kDefaultStartupModeEnabled;
DisplayMode s_display_mode = DisplayMode::kAuto;
bool s_clock_second_sweep_enabled = kDefaultClockSecondSweepEnabled;
bool s_clock_digital_enabled = kDefaultClockDigitalEnabled;
bool s_clock_flip_enabled = false;
std::atomic<uint32_t> s_flip_clock_color{kDefaultFlipClockColor};
bool s_swipe_clock_style_active = false;
ClockStyle s_swipe_clock_style = ClockStyle::kAnalog;
bool s_clock_use_24h = kDefaultClockUse24Hour;
bool s_radar_sweep_enabled = kDefaultRadarSweepEnabled;
bool s_buzzer_enabled = kDefaultBuzzerEnabled;
bool s_flight_history_enabled = kDefaultFlightHistoryEnabled;
bool s_night_mode_enabled = kDefaultNightModeEnabled;
char s_night_mode_start[6] = "22:00";  // HH:MM
char s_night_mode_end[6] = "06:00";    // HH:MM
bool s_alarm_enabled = kDefaultAlarmEnabled;
char s_alarm_time[6] = "07:00";        // HH:MM
bool s_alarm_active = false;           // true when alarm is currently triggered/buzzing
bool s_alarm_muted = false;            // true when alarm was muted (still active but silent)
unsigned long s_alarm_muted_at_ms = 0;

void saveRangeIndex() {
  if (!s_prefs.begin(kPrefsNamespace, false)) {
    return;
  }
  s_prefs.putUChar(kPrefsRangeKey, s_range_index);
  s_prefs.end();
}

void saveUseMiles() {
  if (!s_prefs.begin(kPrefsNamespace, false)) {
    return;
  }
  s_prefs.putBool(kPrefsMilesKey, s_use_miles);
  s_prefs.end();
}

void saveShowRunways() {
  if (!s_prefs.begin(kPrefsNamespace, false)) {
    return;
  }
  s_prefs.putBool(kPrefsRunwaysKey, s_show_runways);
  s_prefs.end();
}

void saveShowGroundAircraft() {
  if (!s_prefs.begin(kPrefsNamespace, false)) {
    return;
  }
  s_prefs.putBool(kPrefsGroundKey, s_show_ground_aircraft);
  s_prefs.end();
}

void saveClockMinuteWindowSec() {
  if (!s_prefs.begin(kPrefsNamespace, false)) {
    return;
  }
  s_prefs.putUChar(kPrefsClockWindowKey, s_clock_minute_window_sec);
  s_prefs.end();
}

void saveLanPortalEnabled() {
  if (!s_prefs.begin(kPrefsNamespace, false)) {
    return;
  }
  s_prefs.putBool(kPrefsLanPortalKey, s_lan_portal_enabled);
  s_prefs.end();
}

void saveClockOnlyMode() {
  if (!s_prefs.begin(kPrefsNamespace, false)) {
    return;
  }
  s_prefs.putBool(kPrefsClockOnlyKey, s_clock_only_enabled);
  s_prefs.end();
}

void saveRadarOnlyMode() {
  if (!s_prefs.begin(kPrefsNamespace, false)) {
    return;
  }
  s_prefs.putBool(kPrefsRadarOnlyKey, s_radar_only_enabled);
  s_prefs.end();
}

void saveClockSecondSweepMode() {
  if (!s_prefs.begin(kPrefsNamespace, false)) {
    return;
  }
  s_prefs.putBool(kPrefsClockSweepKey, s_clock_second_sweep_enabled);
  s_prefs.end();
}

void saveClock24HourMode() {
  if (!s_prefs.begin(kPrefsNamespace, false)) {
    return;
  }
  s_prefs.putBool(kPrefsClock24hKey, s_clock_use_24h);
  s_prefs.end();
}

void saveRadarSweepMode() {
  if (!s_prefs.begin(kPrefsNamespace, false)) {
    return;
  }
  s_prefs.putBool(kPrefsRadarSweepKey, s_radar_sweep_enabled);
  s_prefs.end();
}

void saveFlightHistoryEnabled() {
  if (!s_prefs.begin(kPrefsNamespace, false)) {
    return;
  }
  s_prefs.putBool(kPrefsFlightHistoryKey, s_flight_history_enabled);
  s_prefs.end();
}

bool portalCheckboxChecked(const char* value) {
  if (value == nullptr || value[0] == '\0') {
    return false;
  }
  // WiFiManager checkbox submits its value= attribute ("T", or "F" if we prefilled F).
  if ((value[0] == 'T' || value[0] == 't' || value[0] == 'F' || value[0] == 'f') &&
      value[1] == '\0') {
    return true;
  }
  return strcmp(value, "on") == 0;
}

}  // namespace

void rangeInit() {
  if (!s_prefs.begin(kPrefsNamespace, true)) {
    return;
  }
  const uint8_t saved = s_prefs.getUChar(kPrefsRangeKey, kDefaultRangeIndex);
  s_range_index =
      (saved < kRangePresetCount) ? saved : kDefaultRangeIndex;
  s_use_miles = s_prefs.getBool(kPrefsMilesKey, true);
  s_show_runways = s_prefs.getBool(kPrefsRunwaysKey, true);
  s_airport_category_mask = s_prefs.getUChar(kPrefsAirportCategoriesKey, 0) & 15;
    s_show_ground_aircraft =
      s_prefs.getBool(kPrefsGroundKey, config::kAdsbShowGroundAircraft);
    const uint8_t saved_clock_window =
      s_prefs.getUChar(kPrefsClockWindowKey, kDefaultClockMinuteWindowSec);
    s_clock_minute_window_sec =
      (saved_clock_window <= kMaxClockMinuteWindowSec)
        ? saved_clock_window
        : kDefaultClockMinuteWindowSec;
    if (s_prefs.isKey(kPrefsLanPortalKey)) {
      s_lan_portal_enabled =
          s_prefs.getBool(kPrefsLanPortalKey, kDefaultLanPortalEnabled);
    } else {
      s_lan_portal_enabled = kDefaultLanPortalEnabled;
    }
    s_clock_only_enabled = s_prefs.getBool(kPrefsClockOnlyKey, kDefaultClockOnlyEnabled);
    s_radar_only_enabled = s_prefs.getBool(kPrefsRadarOnlyKey, kDefaultRadarOnlyEnabled);
    s_startup_mode_enabled =
        s_prefs.getBool(kPrefsStartupModeKey, kDefaultStartupModeEnabled);
    if (!s_startup_mode_enabled) {
      s_display_mode = DisplayMode::kAuto;
      s_clock_only_enabled = false;
      s_radar_only_enabled = false;
    } else if (s_prefs.isKey(kPrefsDisplayModeKey)) {
      const uint8_t saved_mode = s_prefs.getUChar(kPrefsDisplayModeKey, 0);
      s_display_mode = saved_mode <= static_cast<uint8_t>(DisplayMode::kRadarMetar)
                           ? static_cast<DisplayMode>(saved_mode)
                           : DisplayMode::kAuto;
    } else if (s_radar_only_enabled) {
      s_display_mode = DisplayMode::kRadar;
    } else if (s_clock_only_enabled) {
      s_display_mode = DisplayMode::kClock;
    } else {
      s_display_mode = DisplayMode::kAuto;
    }
    s_clock_only_enabled = s_display_mode == DisplayMode::kClock;
    s_clock_second_sweep_enabled =
        s_prefs.getBool(kPrefsClockSweepKey, kDefaultClockSecondSweepEnabled);
    s_clock_digital_enabled =
      s_prefs.getBool(kPrefsClockDigitalKey, kDefaultClockDigitalEnabled);
    s_clock_flip_enabled = s_prefs.getBool(kPrefsClockFlipKey, false);
    const uint32_t flip_color =
        s_prefs.getUInt(kPrefsFlipColorKey, kDefaultFlipClockColor);
    if (flip_color <= 0xffffff) {
      s_flip_clock_color = flip_color;
    } else {
      PR_SERIAL.println("[Clock] Invalid saved flip-clock color; using default");
      s_flip_clock_color = kDefaultFlipClockColor;
    }
    s_clock_use_24h =
      s_prefs.getBool(kPrefsClock24hKey, kDefaultClockUse24Hour);
    s_radar_sweep_enabled =
      s_prefs.getBool(kPrefsRadarSweepKey, kDefaultRadarSweepEnabled);
    s_buzzer_enabled = s_prefs.getBool(kPrefsBuzzerKey, kDefaultBuzzerEnabled);
    s_flight_history_enabled =
      s_prefs.getBool(kPrefsFlightHistoryKey, kDefaultFlightHistoryEnabled);
    s_night_mode_enabled = s_prefs.getBool(kPrefsNightModeKey, kDefaultNightModeEnabled);
    String nm_start = s_prefs.getString(kPrefsNightStartKey, "22:00");
    String nm_end = s_prefs.getString(kPrefsNightEndKey, "06:00");
    strlcpy(s_night_mode_start, nm_start.c_str(), sizeof(s_night_mode_start));
    strlcpy(s_night_mode_end, nm_end.c_str(), sizeof(s_night_mode_end));
    
    s_alarm_enabled = s_prefs.getBool(kPrefsAlarmEnabledKey, kDefaultAlarmEnabled);
    String alarm_time_str = s_prefs.getString(kPrefsAlarmTimeKey, "07:00");
    strlcpy(s_alarm_time, alarm_time_str.c_str(), sizeof(s_alarm_time));
  s_prefs.end();
}

void rangeNext() {
  s_range_index = static_cast<uint8_t>((s_range_index + 1) % kRangePresetCount);
  saveRangeIndex();
}

const RangePreset& rangeCurrent() { return kRangePresets[s_range_index]; }

uint8_t rangeIndex() { return s_range_index; }

float fetchRadiusKm() {
  const float outer_km = rangeCurrent().outer_km;
  const float screen_r_px =
      static_cast<float>(kCenterX - kBeyondRingScreenMarginPx);
  return outer_km * (screen_r_px / static_cast<float>(kGridOuterRadius));
}

bool useMiles() { return s_use_miles; }

bool showRunways() { return s_show_runways; }

uint8_t airportCategoryMask() { return s_airport_category_mask; }

void saveAirportCategoryMask(uint8_t mask) {
  s_airport_category_mask = mask & 15;
  if (!s_prefs.begin(kPrefsNamespace, false)) {
    PR_SERIAL.println("Unable to save airport category settings");
    return;
  }
  s_prefs.putUChar(kPrefsAirportCategoriesKey, s_airport_category_mask);
  s_prefs.end();
}

bool showGroundAircraft() { return s_show_ground_aircraft; }

uint8_t clockMinuteWindowSec() { return s_clock_minute_window_sec; }

bool lanPortalEnabled() { return s_lan_portal_enabled; }

bool clockOnlyModeEnabled() { return s_clock_only_enabled.load(); }

bool radarOnlyModeEnabled() { return s_radar_only_enabled; }

bool clockSecondHandSweepEnabled() { return s_clock_second_sweep_enabled; }

ClockStyle clockStyle() {
  return s_clock_flip_enabled ? ClockStyle::kFlip
                              : s_clock_digital_enabled ? ClockStyle::kDigital
                                                        : ClockStyle::kAnalog;
}

ClockStyle effectiveClockStyle() {
  return s_swipe_clock_style_active ? s_swipe_clock_style : clockStyle();
}

bool clockDigitalModeEnabled() { return effectiveClockStyle() == ClockStyle::kDigital; }

void setClockStyle(ClockStyle style) {
  s_clock_digital_enabled = style == ClockStyle::kDigital;
  s_clock_flip_enabled = style == ClockStyle::kFlip;
  s_swipe_clock_style_active = false;
  if (!s_prefs.begin(kPrefsNamespace, false)) {
    return;
  }
  s_prefs.putBool(kPrefsClockDigitalKey, s_clock_digital_enabled);
  s_prefs.putBool(kPrefsClockFlipKey, s_clock_flip_enabled);
  s_prefs.end();
}

void setSwipeClockStyle(ClockStyle style) {
  s_swipe_clock_style = style;
  s_swipe_clock_style_active = true;
}

uint32_t flipClockColor() { return s_flip_clock_color.load(); }

bool saveFlipClockColor(uint32_t color) {
  if (color > 0xffffff) return false;
  if (color == s_flip_clock_color.load()) return true;
  Preferences prefs;
  if (!prefs.begin(kPrefsNamespace, false)) {
    PR_SERIAL.println("[Clock] Unable to open flip-clock color preferences");
    return false;
  }
  const bool saved = prefs.putUInt(kPrefsFlipColorKey, color) == sizeof(color);
  prefs.end();
  if (!saved) {
    PR_SERIAL.println("[Clock] Unable to save flip-clock color");
    return false;
  }
  s_flip_clock_color = color;
  return true;
}

void setClockDigitalModeEnabled(bool enabled) {
  setClockStyle(enabled ? ClockStyle::kDigital : ClockStyle::kAnalog);
}

bool clockUse24HourFormat() { return s_clock_use_24h; }

bool radarSweepEnabled() { return s_radar_sweep_enabled; }

bool buzzerEnabled() { return s_buzzer_enabled; }

bool flightHistoryEnabled() { return s_flight_history_enabled; }

bool startupModeEnabled() { return s_startup_mode_enabled; }

void saveStartupModeFromPortal(const char* checkbox_value) {
  s_startup_mode_enabled = portalCheckboxChecked(checkbox_value);
  if (!s_prefs.begin(kPrefsNamespace, false)) {
    return;
  }
  s_prefs.putBool(kPrefsStartupModeKey, s_startup_mode_enabled);
  s_prefs.end();
}

DisplayMode displayMode() {
  return s_display_mode;
}

void setDisplayMode(DisplayMode mode) {
  s_display_mode = mode;
  switch (mode) {
    case DisplayMode::kAuto:
      s_clock_only_enabled = false;
      s_radar_only_enabled = false;
      break;
    case DisplayMode::kClock:
      s_clock_only_enabled = true;
      s_radar_only_enabled = false;
      break;
    case DisplayMode::kRadar:
      s_clock_only_enabled = false;
      s_radar_only_enabled = true;
      break;
    case DisplayMode::kMetar:
    case DisplayMode::kRadarMetar:
      s_clock_only_enabled = false;
      s_radar_only_enabled = false;
      break;
  }

  saveClockOnlyMode();
  saveRadarOnlyMode();
  if (s_prefs.begin(kPrefsNamespace, false)) {
    s_prefs.putUChar(kPrefsDisplayModeKey, static_cast<uint8_t>(s_display_mode));
    s_prefs.end();
  }
}

namespace {
bool s_swipe_override_active = false;
DisplayMode s_swipe_override_mode = DisplayMode::kAuto;
}  // namespace

DisplayMode effectiveDisplayMode() {
  return s_swipe_override_active ? s_swipe_override_mode : displayMode();
}

void setSwipeDisplayOverride(DisplayMode mode) {
  s_swipe_override_active = true;
  s_swipe_override_mode = mode;
}

void clearSwipeDisplayOverride() {
  s_swipe_override_active = false;
  s_swipe_clock_style_active = false;
}

bool hasSwipeDisplayOverride() { return s_swipe_override_active; }

void saveMilesFromPortal(const char* checkbox_value) {
  s_use_miles = portalCheckboxChecked(checkbox_value);
  saveUseMiles();
  PR_SERIAL.printf("Distance units: %s\n", s_use_miles ? "miles" : "km");
}

void saveRunwaysFromPortal(const char* checkbox_value) {
  s_show_runways = portalCheckboxChecked(checkbox_value);
  saveShowRunways();
  PR_SERIAL.printf("Runway overlay: %s\n", s_show_runways ? "on" : "off");
}

void saveShowGroundAircraftFromPortal(const char* checkbox_value) {
  s_show_ground_aircraft = portalCheckboxChecked(checkbox_value);
  saveShowGroundAircraft();
  PR_SERIAL.printf("Show ground aircraft: %s\n",
                s_show_ground_aircraft ? "on" : "off");
}

void saveRangeIndexFromPortal(const char* index_value) {
  if (index_value == nullptr || index_value[0] == '\0') {
    return;
  }

  char* end = nullptr;
  long index = strtol(index_value, &end, 10);
  if (end == index_value || (end != nullptr && *end != '\0')) {
    PR_SERIAL.printf("Range preset unchanged (invalid value: '%s')\n", index_value);
    return;
  }

  if (index < 0) {
    index = 0;
  }
  if (index >= static_cast<long>(kRangePresetCount)) {
    index = static_cast<long>(kRangePresetCount) - 1;
  }

  s_range_index = static_cast<uint8_t>(index);
  saveRangeIndex();
  PR_SERIAL.printf("Range preset index: %u (ring3 %.0f km)\n",
                static_cast<unsigned>(s_range_index),
                static_cast<double>(kRangePresets[s_range_index].ring3_km));
}

void saveRangeMilesFromPortal(const char* miles_value) {
  if (miles_value == nullptr || miles_value[0] == '\0') {
    return;
  }

  char* end = nullptr;
  const float miles = strtof(miles_value, &end);
  if (end == miles_value || (end != nullptr && *end != '\0') ||
      !std::isfinite(miles)) {
    PR_SERIAL.printf("Range preset unchanged (invalid miles value: '%s')\n",
                  miles_value);
    return;
  }

  const int miles_int = static_cast<int>(lroundf(miles));
  bool allowed = false;
  for (const int v : {1, 5, 10, 15, 20, 25}) {
    if (miles_int == v) {
      allowed = true;
      break;
    }
  }
  if (!allowed) {
    PR_SERIAL.printf("Range preset unchanged (unsupported miles value: '%s')\n",
                  miles_value);
    return;
  }

  uint8_t best_index = 0;
  float best_error = 1e9f;
  for (uint8_t i = 0; i < kRangePresetCount; ++i) {
    const float preset_miles = kRangePresets[i].ring3_km / kKmPerMile;
    const float error = fabsf(preset_miles - miles);
    if (error < best_error) {
      best_error = error;
      best_index = i;
    }
  }

  s_range_index = best_index;
  saveRangeIndex();
  PR_SERIAL.printf("Range preset: %.2f mi (index %u)\n",
                static_cast<double>(kRangePresets[s_range_index].ring3_km /
                                    kKmPerMile),
                static_cast<unsigned>(s_range_index));
}

void saveClockMinuteWindowSecFromPortal(const char* seconds_value) {
  if (seconds_value == nullptr || seconds_value[0] == '\0') {
    return;
  }

  char* end = nullptr;
  long seconds = strtol(seconds_value, &end, 10);
  if (end == seconds_value || (end != nullptr && *end != '\0')) {
    PR_SERIAL.printf("Clock minute window unchanged (invalid value: '%s')\n",
                  seconds_value);
    return;
  }

  if (seconds < kMinClockMinuteWindowSec) {
    seconds = kMinClockMinuteWindowSec;
  }
  if (seconds > kMaxClockMinuteWindowSec) {
    seconds = kMaxClockMinuteWindowSec;
  }

  s_clock_minute_window_sec = static_cast<uint8_t>(seconds);
  saveClockMinuteWindowSec();
  PR_SERIAL.printf("Clock minute window: %u s\n",
                static_cast<unsigned>(s_clock_minute_window_sec));
}

void saveLanPortalEnabledFromPortal(const char* checkbox_value) {
  s_lan_portal_enabled = portalCheckboxChecked(checkbox_value);
  saveLanPortalEnabled();
  PR_SERIAL.printf("LAN portal: %s\n", s_lan_portal_enabled ? "always-on" : "off");
}

void saveClockOnlyModeFromPortal(const char* checkbox_value) {
  const bool enabled = portalCheckboxChecked(checkbox_value);
  setDisplayMode(enabled ? DisplayMode::kClock : DisplayMode::kAuto);
  PR_SERIAL.printf("Clock-only mode: %s\n", s_clock_only_enabled ? "on" : "off");
}

void saveRadarOnlyModeFromPortal(const char* checkbox_value) {
  const bool enabled = portalCheckboxChecked(checkbox_value);
  setDisplayMode(enabled ? DisplayMode::kRadar : DisplayMode::kAuto);
  PR_SERIAL.printf("Radar-only mode: %s\n", s_radar_only_enabled ? "on" : "off");
}

void saveClockSecondHandSweepFromPortal(const char* checkbox_value) {
  s_clock_second_sweep_enabled = portalCheckboxChecked(checkbox_value);
  saveClockSecondSweepMode();
  PR_SERIAL.printf("Clock second hand: %s\n",
                s_clock_second_sweep_enabled ? "sweep" : "tick");
}

void saveClockDigitalModeFromPortal(const char* checkbox_value) {
  setClockDigitalModeEnabled(portalCheckboxChecked(checkbox_value));
  PR_SERIAL.printf("Clock style: %s\n", s_clock_digital_enabled ? "digital" : "analog");
}

void saveClockUse24HourFromPortal(const char* checkbox_value) {
  s_clock_use_24h = portalCheckboxChecked(checkbox_value);
  saveClock24HourMode();
  PR_SERIAL.printf("Clock time format: %s\n", s_clock_use_24h ? "24-hour" : "12-hour");
}

void saveRadarSweepFromPortal(const char* checkbox_value) {
  s_radar_sweep_enabled = portalCheckboxChecked(checkbox_value);
  saveRadarSweepMode();
  PR_SERIAL.printf("Radar sweep arm: %s\n", s_radar_sweep_enabled ? "sweep" : "tick");
}

void saveFlightHistoryFromPortal(const char* checkbox_value) {
  s_flight_history_enabled = portalCheckboxChecked(checkbox_value);
  saveFlightHistoryEnabled();
  PR_SERIAL.printf("Flight history: %s\n", s_flight_history_enabled ? "on" : "off");
}

void saveBuzzerEnabledFromPortal(const char* checkbox_value) {
  s_buzzer_enabled = portalCheckboxChecked(checkbox_value);
  if (s_prefs.begin(kPrefsNamespace, false)) {
    s_prefs.putBool(kPrefsBuzzerKey, s_buzzer_enabled);
    s_prefs.end();
  }
  PR_SERIAL.printf("Emergency buzzer: %s\n", s_buzzer_enabled ? "on" : "off");
}

bool nightModeEnabled() { return s_night_mode_enabled; }

const char* nightModeStart() { return s_night_mode_start; }

const char* nightModeEnd() { return s_night_mode_end; }

void saveNightModeFromPortal(const char* checkbox_value, const char* start_time, const char* end_time) {
  s_night_mode_enabled = portalCheckboxChecked(checkbox_value);
  if (start_time != nullptr && start_time[0] != '\0') {
    strlcpy(s_night_mode_start, start_time, sizeof(s_night_mode_start));
  }
  if (end_time != nullptr && end_time[0] != '\0') {
    strlcpy(s_night_mode_end, end_time, sizeof(s_night_mode_end));
  }
  if (s_prefs.begin(kPrefsNamespace, false)) {
    s_prefs.putBool(kPrefsNightModeKey, s_night_mode_enabled);
    s_prefs.putString(kPrefsNightStartKey, s_night_mode_start);
    s_prefs.putString(kPrefsNightEndKey, s_night_mode_end);
    s_prefs.end();
  }
  PR_SERIAL.printf("Night mode: %s (start=%s end=%s)\n", 
                s_night_mode_enabled ? "on" : "off", 
                s_night_mode_start, 
                s_night_mode_end);
}

bool alarmEnabled() { return s_alarm_enabled; }

const char* alarmTime() { return s_alarm_time; }

void saveAlarmFromPortal(const char* checkbox_value, const char* alarm_time) {
  s_alarm_enabled = portalCheckboxChecked(checkbox_value);
  if (alarm_time != nullptr && alarm_time[0] != '\0') {
    strlcpy(s_alarm_time, alarm_time, sizeof(s_alarm_time));
  }
  if (s_prefs.begin(kPrefsNamespace, false)) {
    s_prefs.putBool(kPrefsAlarmEnabledKey, s_alarm_enabled);
    s_prefs.putString(kPrefsAlarmTimeKey, s_alarm_time);
    s_prefs.end();
  }
  PR_SERIAL.printf("Alarm: %s (time=%s)\n", 
                s_alarm_enabled ? "on" : "off", 
                s_alarm_time);
  // Reset alarm state when settings change
  s_alarm_active = false;
  s_alarm_muted = false;
  s_alarm_muted_at_ms = 0;
}

void setNightModeEnabled(bool enabled) {
  s_night_mode_enabled = enabled;
  if (s_prefs.begin(kPrefsNamespace, false)) {
    s_prefs.putBool(kPrefsNightModeKey, s_night_mode_enabled);
    s_prefs.end();
  }
  PR_SERIAL.printf("Night mode: %s\n", s_night_mode_enabled ? "on" : "off");
}

void setAlarmEnabled(bool enabled) {
  s_alarm_enabled = enabled;
  if (s_prefs.begin(kPrefsNamespace, false)) {
    s_prefs.putBool(kPrefsAlarmEnabledKey, s_alarm_enabled);
    s_prefs.end();
  }
  PR_SERIAL.printf("Alarm: %s\n", s_alarm_enabled ? "on" : "off");
  // Reset alarm state when settings change
  s_alarm_active = false;
  s_alarm_muted = false;
  s_alarm_muted_at_ms = 0;
}

bool isAlarmActive() { return s_alarm_active && s_alarm_enabled; }
bool isAlarmMuted() {
  if (s_alarm_muted && s_alarm_active) {
    const unsigned long now_ms = millis();
    if (static_cast<long>(now_ms - s_alarm_muted_at_ms) >=
        static_cast<long>(kAlarmMuteDurationMs)) {
      s_alarm_muted = false;
      s_alarm_muted_at_ms = 0;
      PR_SERIAL.println("Alarm mute expired (2 min), chime resumed");
    }
  }
  return s_alarm_muted;
}

void activateAlarm() {
  if (s_alarm_enabled) {
    s_alarm_active = true;
    s_alarm_muted = false;
    s_alarm_muted_at_ms = 0;
  }
}

void muteAlarm() {
  if (s_alarm_active && s_alarm_enabled) {
    s_alarm_muted = true;
    s_alarm_muted_at_ms = millis();
  }
}

void stopAlarm() {
  s_alarm_active = false;
  s_alarm_muted = false;
  s_alarm_muted_at_ms = 0;
}

void formatRing3Label(char* buf, size_t len, float ring3_km, bool use_miles) {
  if (use_miles) {
    const int mi = static_cast<int>(lroundf(ring3_km / kKmPerMile));
    snprintf(buf, len, "%dmi", mi);
  } else {
    const int km = static_cast<int>(lroundf(ring3_km));
    snprintf(buf, len, "%dkm", km);
  }
}

void formatCurrentRing3Label(char* buf, size_t len) {
  formatRing3Label(buf, len, rangeCurrent().ring3_km, s_use_miles);
}

void unitsReset() {
  s_use_miles = true;
  s_show_runways = true;
  s_show_ground_aircraft = config::kAdsbShowGroundAircraft;
  s_clock_minute_window_sec = kDefaultClockMinuteWindowSec;
  s_lan_portal_enabled = kDefaultLanPortalEnabled;
  s_clock_only_enabled = kDefaultClockOnlyEnabled;
  s_radar_only_enabled = kDefaultRadarOnlyEnabled;
  s_display_mode = DisplayMode::kAuto;
  s_clock_second_sweep_enabled = kDefaultClockSecondSweepEnabled;
  s_clock_digital_enabled = kDefaultClockDigitalEnabled;
  s_flip_clock_color = kDefaultFlipClockColor;
  s_clock_use_24h = kDefaultClockUse24Hour;
  s_radar_sweep_enabled = kDefaultRadarSweepEnabled;
  if (s_prefs.begin(kPrefsNamespace, false)) {
    s_prefs.remove(kPrefsMilesKey);
    s_prefs.remove(kPrefsRunwaysKey);
    s_prefs.remove(kPrefsGroundKey);
    s_prefs.remove(kPrefsClockWindowKey);
    s_prefs.remove(kPrefsLanPortalKey);
    s_prefs.remove(kPrefsClockOnlyKey);
    s_prefs.remove(kPrefsRadarOnlyKey);
    s_prefs.remove(kPrefsDisplayModeKey);
    s_prefs.remove(kPrefsClockSweepKey);
    s_prefs.remove(kPrefsClockDigitalKey);
    s_prefs.remove(kPrefsFlipColorKey);
    s_prefs.remove(kPrefsClock24hKey);
    s_prefs.remove(kPrefsRadarSweepKey);
    s_prefs.remove(kPrefsBuzzerKey);
    s_prefs.end();
  }
}

}  // namespace ui::radar
