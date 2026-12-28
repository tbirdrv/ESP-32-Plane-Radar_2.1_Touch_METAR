/**
 * Plane Radar — WiFi setup, then radar UI on the round GC9A01 display.
 */

#include <Arduino.h>
#include <Preferences.h>
#include <WiFi.h>
#include <cmath>

#if defined(ESP32)
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#endif

#include "config.h"
#include "hardware/display.h"
#include "hardware/touch.h"
#include "services/adsb_client.h"
#include "services/nearby_airports.h"
#include "services/radar_location.h"
#include "services/persistent_storage.h"
#include "services/reboot_log.h"
#include "services/runway_cache.h"
#include "services/flight_history.h"
#include "services/metar.h"
#include "services/time_sync.h"
#include "services/timezone_calc.h"
#include "services/weather.h"
#include "services/web_portal.h"
#include "services/wifi_setup.h"
#include "ui/radar_display.h"
#include "ui/metar_display.h"
#include "ui/radar_range.h"
#include "ui/radar_theme.h"
#include "ui/status_screens.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

namespace {

bool g_radar_visible = false;
unsigned long g_wifi_down_since = 0;
unsigned long g_last_reconnect_ms = 0;
unsigned long g_last_adsb_fetch_ms = 0;
// Track clock refresh when no aircraft (update every second)
unsigned long g_last_clock_ms = 0;
bool g_prev_wifi_connected = false;
bool g_showing_ip_screen = false;
bool g_mode_menu_open = false;
bool g_mode_menu_wait_for_release = false;
bool g_mode_hold_candidate = false;
bool g_mode_touch_was_down = false;
unsigned long g_mode_hold_start_ms = 0;
unsigned long g_mode_menu_opened_ms = 0;
unsigned long g_mode_last_down_ms = 0;
bool g_brightness_hold_candidate = false;
bool g_brightness_wait_for_release = false;
unsigned long g_brightness_hold_start_ms = 0;
uint8_t g_brightness_level_index = 0;
int g_mode_menu_highlight_row = -1;
bool g_mode_menu_tracking_touch = false;
bool g_mode_menu_brightness_override = false;
uint8_t g_mode_menu_previous_brightness_level_index = 0;
bool g_settings_view_active = false;
bool g_settings_editing_time = false;
int g_settings_editing_field = -1;  // 0=NM start, 1=NM end, 2=Alarm time
int g_settings_edit_hours = 0;
int g_settings_edit_mins = 0;
int g_settings_nm_selected_time = 0;  // For NM picker: 0=start, 1=end (when field=0)
int g_settings_nm_start_hours = 22;  // Temporary edit buffers for NM times
int g_settings_nm_start_mins = 0;
int g_settings_nm_end_hours = 6;
int g_settings_nm_end_mins = 0;
unsigned long g_settings_last_tap_ms = 0;  // Debounce taps
static LGFX_Sprite s_settings_sprite(&tft);
int g_settings_last_tap_x = -1;  // Last tap position for visual feedback
int g_settings_last_tap_y = -1;
unsigned long g_settings_last_tap_time_ms = 0;  // When the last tap was detected
bool g_settings_needs_redraw = false;  // Redraw only when necessary
bool g_range_hold_candidate = false;
bool g_range_wait_for_release = false;
unsigned long g_range_hold_start_ms = 0;
enum class HoldHintType : uint8_t {
  kNone,
  kMode,
  kBrightness,
  kSettings,
};
HoldHintType g_hold_hint_type = HoldHintType::kNone;
uint8_t g_hold_hint_percent = 0;
bool g_hold_hint_needs_clear = false;

// Set false to revert to the current synchronous fetch loop.
constexpr bool kUseAsyncAdsbFetch = true;

#if defined(ESP32)
TaskHandle_t g_adsb_fetch_task = nullptr;
portMUX_TYPE g_adsb_fetch_state_mux = portMUX_INITIALIZER_UNLOCKED;
bool g_adsb_fetch_running = false;
bool g_adsb_fetch_requested = false;
bool g_adsb_fetch_complete = false;
bool g_adsb_fetch_success = false;
portMUX_TYPE g_ota_update_state_mux = portMUX_INITIALIZER_UNLOCKED;
bool g_ota_update_task_running = false;
bool g_ota_install_task_running = false;
bool g_ota_install_complete = false;
bool g_ota_install_success = false;
uint32_t g_ota_restart_at_ms = 0;
uint32_t g_ota_next_check_ms = 0;
#endif
bool g_ota_prompt_drawn = false;
bool g_ota_prompt_drawn_installing = false;
bool g_ota_prompt_drawn_failed = false;
bool g_ota_prompt_drawn_installed = false;

constexpr unsigned long kModeHoldMs = 1000;
constexpr unsigned long kBrightnessHoldMs = 1000;
constexpr unsigned long kRangeHoldMs = 500;
constexpr unsigned long kSettingsExitHoldMs = 1500;  // 1.5s to exit settings view
constexpr unsigned long kHoldHintStartMs = 500;
constexpr unsigned long kHoldTriggerDebounceMs = 350;
constexpr unsigned long kLoopYieldMs = 5;
constexpr unsigned long kModeMenuTimeoutMs = 15000;
constexpr unsigned long kModeLiftGraceMs = 180;
constexpr uint8_t kBrightnessLevels[] = {255, 120, 40};
constexpr int kModeHoldZoneMaxY = (config::kDisplayHeight / 2) - 1;
constexpr int kBrightnessHoldZoneMinY = config::kDisplayHeight / 2;

constexpr int kModeMenuRowCount = 10;
constexpr int kModeMenuAutoRow = 0;
constexpr int kModeMenuClockAnalogRow = 1;
constexpr int kModeMenuClockDigitalRow = 2;
constexpr int kModeMenuClockFlipRow = 3;
constexpr int kModeMenuRadarRow = 4;
constexpr int kModeMenuMetarRow = 5;
constexpr int kModeMenuRadarMetarRow = 6;
constexpr int kModeMenuBriefingRow = 7;
constexpr int kModeMenuLocationsRow = 8;
constexpr int kModeMenuSettingsRow = 9;
constexpr int kModeMenuCancelRow = kModeMenuRowCount;
constexpr int kModeMenuRowX = 78;
constexpr int kModeMenuRowW = config::kDisplayWidth - (kModeMenuRowX * 2);
constexpr int kModeMenuRowH = 32;
constexpr int kModeMenuRowGap = 1;
constexpr int kModeMenuTop = 34;
constexpr int kModeMenuCancelH = 40;
constexpr int kModeMenuCancelY = 372;
constexpr int kModeMenuFooterY = 424;

// Settings view row positioning
struct SettingsRowRect {
  int y;
  int h;
};
constexpr SettingsRowRect kSettingsRows[] = {
    {120, 50},  // Night Mode
    {180, 50},  // Alarm
};
constexpr int kSettingsRowCount = sizeof(kSettingsRows) / sizeof(kSettingsRows[0]);
constexpr int kSettingsExitHintY = 420;

constexpr int kRangeTouchCenterX = ui::radar::kCenterX;
constexpr int kRangeTouchCenterY = ui::radar::kCenterY;
constexpr int kRangeTouchRadiusPx = 48;

int currentModeMenuRow() {
  switch (ui::radar::displayMode()) {
    case ui::radar::DisplayMode::kClock:
      return ui::radar::clockStyle() == ui::radar::ClockStyle::kFlip
                 ? kModeMenuClockFlipRow
                 : ui::radar::clockStyle() == ui::radar::ClockStyle::kDigital
                       ? kModeMenuClockDigitalRow : kModeMenuClockAnalogRow;
    case ui::radar::DisplayMode::kRadar:
      return kModeMenuRadarRow;
    case ui::radar::DisplayMode::kMetar:
      return kModeMenuMetarRow;
    case ui::radar::DisplayMode::kRadarMetar:
      return kModeMenuRadarMetarRow;
    case ui::radar::DisplayMode::kAuto:
    default:
      return kModeMenuAutoRow;
  }
}

void beginModeMenuBrightnessOverride();
void restoreModeMenuBrightness();
void fetchAndDrawAircraft();
bool fetchAircraftDataOnly(bool tick_second_marker);
void drawModeSelectionScreen();
void drawSettingsScreen();
void adsbPollWork();
void adsbBackgroundPollWork();
void cycleBrightnessLevel();
void onRangeTap();
void drawOtaUpdatePrompt(const services::web::OtaUpdateStatus& status,
                         bool installing, bool failed, bool installed);
bool handleOtaUpdatePrompt();
void startOtaUpdateTask(bool install);

#if defined(ESP32)
void adsbFetchTask(void*);
void otaUpdateTask(void*);
#endif

// Helper: check if night mode is currently active
bool isNightModeActive() {
  if (!ui::radar::nightModeEnabled() || !timeSync_isSynced()) {
    return false;
  }
  
  const time_t local_time = tzCalc_getLocalTimeFromCache(timeSync_getUnixTime());
  struct tm* tm_info = localtime(&local_time);
  if (!tm_info) {
    return false;
  }
  
  // Parse start and end times
  const char* start_str = ui::radar::nightModeStart();
  const char* end_str = ui::radar::nightModeEnd();
  
  int start_hour, start_min, end_hour, end_min;
  if (sscanf(start_str, "%d:%d", &start_hour, &start_min) != 2 ||
      sscanf(end_str, "%d:%d", &end_hour, &end_min) != 2) {
    return false;
  }
  
  const int current_hour = tm_info->tm_hour;
  const int current_min = tm_info->tm_min;
  const int current_total_min = current_hour * 60 + current_min;
  const int start_total_min = start_hour * 60 + start_min;
  const int end_total_min = end_hour * 60 + end_min;
  
  // Handle wrap-around (e.g., 22:00 to 06:00 crossing midnight)
  if (start_total_min < end_total_min) {
    return current_total_min >= start_total_min && current_total_min < end_total_min;
  } else {
    return current_total_min >= start_total_min || current_total_min < end_total_min;
  }
}

bool pointInRangeTouchZone(int x, int y) {
  const int dx = x - kRangeTouchCenterX;
  const int dy = y - kRangeTouchCenterY;
  return (dx * dx + dy * dy) <= (kRangeTouchRadiusPx * kRangeTouchRadiusPx);
}

enum class SwipeDisplayState : uint8_t {
  kRadar,
  kBriefing,
  kLocations,
  kClockAnalog,
  kClockDigital,
  kClockFlip,
};

// Timestamp of the last swipe-driven navigation away from the home screen.
// Used to auto-revert back to the persisted display mode after
// kSwipeAutoRevertMs of inactivity, so a swipe never permanently overrides
// an explicit Radar Only / Clock Only setting.
unsigned long g_swipe_away_since_ms = 0;
constexpr unsigned long kSwipeAutoRevertMs = 15000;

SwipeDisplayState homeSwipeDisplayState() {
  const ui::radar::DisplayMode mode = ui::radar::displayMode();
  if (mode == ui::radar::DisplayMode::kRadar ||
      mode == ui::radar::DisplayMode::kAuto ||
      mode == ui::radar::DisplayMode::kMetar ||
      mode == ui::radar::DisplayMode::kRadarMetar) {
    return SwipeDisplayState::kRadar;
  }
  return ui::radar::clockStyle() == ui::radar::ClockStyle::kFlip
             ? SwipeDisplayState::kClockFlip
             : ui::radar::clockStyle() == ui::radar::ClockStyle::kDigital
                   ? SwipeDisplayState::kClockDigital : SwipeDisplayState::kClockAnalog;
}

SwipeDisplayState currentSwipeDisplayState() {
  if (ui::radarDisplayGetViewMode() == ui::radar::ViewMode::kBriefing) {
    return SwipeDisplayState::kBriefing;
  }
  if (ui::radarDisplayGetViewMode() == ui::radar::ViewMode::kLocationPicker) {
    return SwipeDisplayState::kLocations;
  }
  const ui::radar::DisplayMode mode = ui::radar::effectiveDisplayMode();
  if (mode == ui::radar::DisplayMode::kRadar ||
      mode == ui::radar::DisplayMode::kAuto ||
      mode == ui::radar::DisplayMode::kMetar ||
      mode == ui::radar::DisplayMode::kRadarMetar) {
    return SwipeDisplayState::kRadar;
  }
  return ui::radar::effectiveClockStyle() == ui::radar::ClockStyle::kFlip
             ? SwipeDisplayState::kClockFlip
             : ui::radar::clockDigitalModeEnabled()
                   ? SwipeDisplayState::kClockDigital : SwipeDisplayState::kClockAnalog;
}

SwipeDisplayState nextSwipeDisplayState(SwipeDisplayState state, bool forward) {
  if (forward) {
    switch (state) {
      case SwipeDisplayState::kRadar:
        return SwipeDisplayState::kBriefing;
      case SwipeDisplayState::kBriefing:
        return SwipeDisplayState::kLocations;
      case SwipeDisplayState::kLocations:
        return SwipeDisplayState::kClockAnalog;
      case SwipeDisplayState::kClockAnalog:
        return SwipeDisplayState::kClockDigital;
      case SwipeDisplayState::kClockDigital:
        return SwipeDisplayState::kClockFlip;
      case SwipeDisplayState::kClockFlip:
      default:
        return SwipeDisplayState::kRadar;
    }
  }

  // Reverse traversal of the same circle used going forward (Radar ->
  // Briefing -> Locations -> ClockAnalog -> ClockDigital -> ClockFlip -> Radar), so
  // swiping either direction always cycles back around to the start screen.
  switch (state) {
    case SwipeDisplayState::kRadar:
      return SwipeDisplayState::kClockFlip;
    case SwipeDisplayState::kBriefing:
      return SwipeDisplayState::kRadar;
    case SwipeDisplayState::kLocations:
      return SwipeDisplayState::kBriefing;
    case SwipeDisplayState::kClockAnalog:
      return SwipeDisplayState::kLocations;
    case SwipeDisplayState::kClockDigital:
      return SwipeDisplayState::kClockAnalog;
    case SwipeDisplayState::kClockFlip:
    default:
      return SwipeDisplayState::kClockDigital;
  }
}

// Applies a swiped-to screen as a temporary override: it never persists a
// change to the saved display mode, so the configured mode (e.g. Radar Only)
// is preserved and can be restored once the swipe-away timer expires.
void applySwipeDisplayState(SwipeDisplayState state) {
  const SwipeDisplayState home = homeSwipeDisplayState();
  switch (state) {
    case SwipeDisplayState::kRadar:
      // If Radar is also the persisted home mode, no override is needed;
      // otherwise (persisted mode is Clock) temporarily override to Radar.
      if (ui::radar::displayMode() != ui::radar::DisplayMode::kRadar &&
          ui::radar::displayMode() != ui::radar::DisplayMode::kAuto) {
        ui::radar::setSwipeDisplayOverride(ui::radar::DisplayMode::kRadar);
      } else {
        ui::radar::clearSwipeDisplayOverride();
      }
      break;
    case SwipeDisplayState::kBriefing:
      ui::radarDisplayShowAirportBriefing();
      break;
    case SwipeDisplayState::kLocations:
      ui::radarDisplayShowLocationPicker();
      break;
    case SwipeDisplayState::kClockAnalog:
    case SwipeDisplayState::kClockDigital:
    case SwipeDisplayState::kClockFlip:
      if (state == home) {
        ui::radar::clearSwipeDisplayOverride();
      } else {
        ui::radar::setSwipeDisplayOverride(ui::radar::DisplayMode::kClock);
        ui::radar::setSwipeClockStyle(
            state == SwipeDisplayState::kClockFlip ? ui::radar::ClockStyle::kFlip :
            state == SwipeDisplayState::kClockDigital ? ui::radar::ClockStyle::kDigital :
                                                       ui::radar::ClockStyle::kAnalog);
      }
      break;
  }
  g_swipe_away_since_ms = (state == home) ? 0 : millis();
}

const char* swipeDisplayStateName(SwipeDisplayState state) {
  switch (state) {
    case SwipeDisplayState::kRadar:
      return "RADAR";
    case SwipeDisplayState::kBriefing:
      return "BRIEFING";
    case SwipeDisplayState::kLocations:
      return "LOCATIONS";
    case SwipeDisplayState::kClockAnalog:
      return "CLOCK-ANALOG";
    case SwipeDisplayState::kClockDigital:
      return "CLOCK-DIGITAL";
    case SwipeDisplayState::kClockFlip:
      return "CLOCK-FLIP";
    default:
      return "UNKNOWN";
  }
}

bool applySwipeNavigation(hardware::touch::SwipeGesture swipe) {
  if (swipe == hardware::touch::SwipeGesture::kLeft ||
      swipe == hardware::touch::SwipeGesture::kRight) {
    const SwipeDisplayState current = currentSwipeDisplayState();
    const SwipeDisplayState target =
        nextSwipeDisplayState(current, swipe == hardware::touch::SwipeGesture::kRight);

    if (target == current) {
      return false;
    }

    applySwipeDisplayState(target);
    if (target != SwipeDisplayState::kBriefing && target != SwipeDisplayState::kLocations) {
      ui::radarDisplayDraw();
    }
    PR_SERIAL.printf("[SWIPE] %s -> display mode %s\n",
                     swipe == hardware::touch::SwipeGesture::kLeft ? "LEFT" : "RIGHT",
                     swipeDisplayStateName(target));
    return true;
  }

  // Vertical swipes control the digital clock weather sub-page.
  if (!ui::radar::clockDigitalModeEnabled() || !ui::radarDisplayIsClockVisible()) {
    return false;
  }

  if (swipe != hardware::touch::SwipeGesture::kUp &&
      swipe != hardware::touch::SwipeGesture::kDown) {
    return false;
  }

  const bool forecast = swipe == hardware::touch::SwipeGesture::kUp;  // up = forecast
  if (!ui::radarDisplaySelectWeatherPage(forecast)) {
    return false;
  }
  ui::radarDisplayDraw();
  PR_SERIAL.printf("[SWIPE] %s -> weather page %s\n",
                   forecast ? "UP" : "DOWN",
                   forecast ? "FORECAST" : "CURRENT");
  return true;
}

bool handleSwipeNavigation() {
  const ui::radar::ViewMode view_mode = ui::radarDisplayGetViewMode();
  const bool swipe_blocked =
      g_showing_ip_screen || g_mode_menu_open || g_mode_menu_wait_for_release ||
      g_settings_view_active || g_settings_editing_time || g_brightness_wait_for_release ||
      g_range_wait_for_release ||
      (view_mode != ui::radar::ViewMode::kRadar &&
       view_mode != ui::radar::ViewMode::kBriefing &&
       view_mode != ui::radar::ViewMode::kLocationPicker);

  hardware::touch::SwipeGesture swipe = hardware::touch::SwipeGesture::kNone;
  if (!hardware::touch::readSwipe(&swipe)) {
    return false;
  }

  if (swipe_blocked) {
    return false;
  }

  return applySwipeNavigation(swipe);
}

// Automatically returns the display to the configured mode (e.g. Radar Only)
// after kSwipeAutoRevertMs of sitting on a swiped-to screen (Briefing,
// Locations, or Clock). No-op once already back on the home screen.
bool revertSwipeIfExpired() {
  if (g_swipe_away_since_ms == 0) {
    return false;
  }
  if (millis() - g_swipe_away_since_ms < kSwipeAutoRevertMs) {
    return false;
  }
  const SwipeDisplayState home = homeSwipeDisplayState();
  if (currentSwipeDisplayState() == home) {
    g_swipe_away_since_ms = 0;
    return false;
  }
  applySwipeDisplayState(home);
  ui::radarDisplayDraw();
  PR_SERIAL.println("[SWIPE] Auto-revert to configured display mode");
  return true;
}

void drawHoldProgressHint(HoldHintType type, uint8_t percent) {
  const int w = 232;
  const int h = 40;
  const int x = (config::kDisplayWidth - w) / 2;
  const int y = (type == HoldHintType::kMode) ? 18 : (config::kDisplayHeight - h - 18);

  const uint16_t panel_bg = tft.color565(12, 24, 34);
  const uint16_t panel_border = tft.color565(70, 145, 188);
  const uint16_t text_color = tft.color565(232, 245, 250);
  const uint16_t bar_bg = tft.color565(26, 44, 60);
  const uint16_t bar_fg = (type == HoldHintType::kMode)
                              ? tft.color565(120, 220, 120)
                              : tft.color565(120, 200, 255);

  tft.fillRoundRect(x, y, w, h, 9, panel_bg);
  tft.drawRoundRect(x, y, w, h, 9, panel_border);

  constexpr int kBarInsetX = 10;
  constexpr int kBarH = 8;
  const int bar_x = x + kBarInsetX;
  const int bar_y = y + h - kBarH - 8;
  const int bar_w = w - (kBarInsetX * 2);
  tft.fillRoundRect(bar_x, bar_y, bar_w, kBarH, 3, bar_bg);

  const int fill_w = (bar_w * static_cast<int>(percent)) / 100;
  if (fill_w > 0) {
    tft.fillRoundRect(bar_x, bar_y, fill_w, kBarH, 3, bar_fg);
  }

  char label[40];
  const char* action = (type == HoldHintType::kMode) ? "MODE" : "BRIGHTNESS";
  snprintf(label, sizeof(label), "Hold: %s %u%%", action,
           static_cast<unsigned>(percent));
  tft.setTextDatum(textdatum_t::middle_center);
  tft.setTextColor(text_color, panel_bg);
  tft.drawString(label, x + (w / 2), y + 13);
  tft.setTextDatum(textdatum_t::top_left);
}

void setHoldHint(HoldHintType type, unsigned long elapsed_ms,
                 unsigned long total_ms) {
  if (type == HoldHintType::kNone || total_ms == 0) {
    if (g_hold_hint_type != HoldHintType::kNone) {
      g_hold_hint_type = HoldHintType::kNone;
      g_hold_hint_percent = 0;
      g_hold_hint_needs_clear = true;
    }
    return;
  }

    const unsigned long progress_start_ms =
      (total_ms > kHoldHintStartMs) ? kHoldHintStartMs : 0;
    const unsigned long progress_span_ms =
      (total_ms > progress_start_ms) ? (total_ms - progress_start_ms) : total_ms;
    const unsigned long adjusted_elapsed_ms =
      (elapsed_ms > progress_start_ms) ? (elapsed_ms - progress_start_ms) : 0;
    const unsigned long clamped =
      (adjusted_elapsed_ms > progress_span_ms) ? progress_span_ms : adjusted_elapsed_ms;
    const uint8_t percent =
      (progress_span_ms == 0) ? 100
                  : static_cast<uint8_t>((clamped * 100UL) / progress_span_ms);
  if (g_hold_hint_type == type && g_hold_hint_percent == percent) {
    return;
  }

  g_hold_hint_type = type;
  g_hold_hint_percent = percent;
  drawHoldProgressHint(type, percent);
}

void clearHoldHintIfNeeded() {
  if (!g_hold_hint_needs_clear) {
    return;
  }
  g_hold_hint_needs_clear = false;

  // When mode menu is active, avoid redrawing radar/detail here because that
  // can immediately paint over the just-opened menu.
  if (g_mode_menu_open) {
    return;
  }

  if (!g_radar_visible || WiFi.status() != WL_CONNECTED) {
    return;
  }
  ui::radarDisplayRedrawCurrentView();
}

void drawOtaUpdatePrompt(const services::web::OtaUpdateStatus& status,
                         bool installing, bool failed, bool installed) {
  const uint16_t background = tft.color565(5, 10, 14);
  const uint16_t panel = tft.color565(17, 29, 38);
  const uint16_t border = tft.color565(68, 157, 205);
  const uint16_t foreground = tft.color565(242, 247, 250);
  const uint16_t muted = tft.color565(174, 193, 205);
  const int panel_x = 24;
  const int panel_y = 78;
  const int panel_w = 432;
  const int panel_h = 324;
  const int center_x = config::kDisplayWidth / 2;

  tft.fillScreen(background);
  tft.fillRoundRect(panel_x, panel_y, panel_w, panel_h, 24, panel);
  tft.drawRoundRect(panel_x, panel_y, panel_w, panel_h, 24, border);
  tft.setTextDatum(textdatum_t::middle_center);
  tft.setTextColor(foreground, panel);
  tft.setTextSize(2.0f);
  tft.drawString(installed ? "Update Installed" :
                     failed ? "Update Failed" :
                     installing ? "Installing Update" : "Update Available",
                 center_x, 126);

  tft.setTextSize(1.35f);
  if (status.latest_version[0] != '\0') {
    char version_line[48];
    snprintf(version_line, sizeof(version_line), "Version %s",
             status.latest_version);
    tft.drawString(version_line, center_x, 172);
  }

  tft.setTextColor(muted, panel);
  tft.setTextSize(1.15f);
  if (installed) {
    tft.drawString("Firmware and LittleFS are installed.", center_x, 224);
    tft.drawString("Restarting device shortly...", center_x, 264);
  } else if (installing) {
    tft.drawString("Installing firmware + website files.", center_x, 224);
    tft.drawString("Keep powered and online. Do not interrupt.", center_x, 264);
  } else if (failed) {
    tft.drawString("Install failed. Tap RETRY to try again.", center_x, 224);
    tft.drawString("Keep the device powered and online.", center_x, 264);
  } else {
    tft.drawString("Firmware update and required LittleFS files.", center_x, 224);
    tft.drawString("LittleFS is required. Device restarts after install.", center_x, 264);
  }

  if (!installing && !installed) {
    const uint16_t install_bg = tft.color565(28, 104, 60);
    const uint16_t install_border = tft.color565(89, 205, 127);
    const uint16_t skip_bg = tft.color565(65, 50, 44);
    const uint16_t skip_border = tft.color565(190, 145, 110);
    tft.fillRoundRect(54, 318, 176, 62, 16, install_bg);
    tft.drawRoundRect(54, 318, 176, 62, 16, install_border);
    tft.fillRoundRect(250, 318, 176, 62, 16, skip_bg);
    tft.drawRoundRect(250, 318, 176, 62, 16, skip_border);
    tft.setTextColor(foreground, install_bg);
    tft.setTextSize(1.35f);
    tft.drawString(failed ? "RETRY" : "INSTALL", 142, 349);
    tft.setTextColor(foreground, skip_bg);
    tft.drawString("SKIP", 338, 349);
  }
  tft.setTextDatum(textdatum_t::top_left);
}

bool handleOtaUpdatePrompt() {
#if !defined(ESP32)
  return false;
#else
  const services::web::OtaUpdateStatus status =
      services::web::otaUpdateStatus();
  bool task_running = false;
  bool install_task_running = false;
  bool install_complete = false;
  bool install_success = false;
  uint32_t restart_at_ms = 0;
  portENTER_CRITICAL(&g_ota_update_state_mux);
  task_running = g_ota_update_task_running;
  install_task_running = g_ota_install_task_running;
  install_complete = g_ota_install_complete;
  install_success = g_ota_install_success;
  restart_at_ms = g_ota_restart_at_ms;
  portEXIT_CRITICAL(&g_ota_update_state_mux);

  const bool should_prompt =
      status.checked && status.update_available && status.install_supported &&
      !status.skipped;
  const bool installed = install_complete && install_success;
  const bool failed = should_prompt && install_complete && !install_success;
  const bool active = should_prompt || install_task_running || installed;
  if (!active) {
    if (g_ota_prompt_drawn) {
      g_ota_prompt_drawn = false;
      g_ota_prompt_drawn_installing = false;
      g_ota_prompt_drawn_failed = false;
      g_ota_prompt_drawn_installed = false;
      if (g_radar_visible && WiFi.status() == WL_CONNECTED) {
        ui::radarDisplayDraw();
      }
    }
    return false;
  }

  if (!g_ota_prompt_drawn ||
      g_ota_prompt_drawn_installing != install_task_running ||
      g_ota_prompt_drawn_failed != failed ||
      g_ota_prompt_drawn_installed != installed) {
    drawOtaUpdatePrompt(status, install_task_running, failed, installed);
    g_ota_prompt_drawn = true;
    g_ota_prompt_drawn_installing = install_task_running;
    g_ota_prompt_drawn_failed = failed;
    g_ota_prompt_drawn_installed = installed;
  }

  if (installed) {
    if (restart_at_ms != 0 &&
        static_cast<int32_t>(millis() - restart_at_ms) >= 0) {
      ESP.restart();
    }
    return true;
  }
  if (install_task_running || task_running) {
    return true;
  }

  hardware::touch::Point tap{};
  if (!hardware::touch::readTap(&tap) || tap.y < 318 || tap.y >= 380) {
    return true;
  }

  if (tap.x >= 54 && tap.x < 230) {
    startOtaUpdateTask(true);
  } else if (tap.x >= 250 && tap.x < 426) {
    char error[128] = {};
    if (!services::web::skipOtaUpdate(status.latest_version, error,
                                      sizeof(error))) {
      PR_SERIAL.printf("[OTA] Could not skip release: %s\n", error);
    }
    g_ota_prompt_drawn = false;
  }
  return true;
#endif
}

#if defined(ESP32)
void otaUpdateTask(void* arg) {
  const bool install = reinterpret_cast<uintptr_t>(arg) != 0;
  if (install) {
    size_t app_bytes = 0;
    size_t filesystem_bytes = 0;
    char error[128] = {};
    const bool success = services::web::installLatestRelease(
        true, &app_bytes, &filesystem_bytes, error, sizeof(error));
    portENTER_CRITICAL(&g_ota_update_state_mux);
    g_ota_install_complete = true;
    g_ota_install_success = success;
    g_ota_restart_at_ms = success ? millis() + 2500 : 0;
    g_ota_install_task_running = false;
    g_ota_update_task_running = false;
    portEXIT_CRITICAL(&g_ota_update_state_mux);
    if (success) {
      PR_SERIAL.printf("[OTA] Firmware and LittleFS installed (%u / %u bytes)\n",
                       static_cast<unsigned>(app_bytes),
                       static_cast<unsigned>(filesystem_bytes));
    } else {
      PR_SERIAL.printf("[OTA] Combined install failed: %s\n", error);
    }
  } else {
    services::web::OtaUpdateStatus status = {};
    char error[128] = {};
    const bool checked = services::web::refreshOtaUpdateStatus(
        &status, error, sizeof(error));
    portENTER_CRITICAL(&g_ota_update_state_mux);
    g_ota_install_complete = false;
    g_ota_install_success = false;
    g_ota_update_task_running = false;
    portEXIT_CRITICAL(&g_ota_update_state_mux);
    if (!checked) {
      PR_SERIAL.printf("[OTA] Release check failed: %s\n", error);
    } else if (status.update_available) {
      PR_SERIAL.printf("[OTA] Stable update available: %s (app+LittleFS %s)\n",
                       status.latest_version,
                       status.install_supported ? "ready" : "assets missing");
    }
  }
  vTaskDelete(nullptr);
}
#endif

void startOtaUpdateTask(bool install) {
#if defined(ESP32)
  portENTER_CRITICAL(&g_ota_update_state_mux);
  if (g_ota_update_task_running) {
    portEXIT_CRITICAL(&g_ota_update_state_mux);
    return;
  }
  g_ota_update_task_running = true;
  g_ota_install_task_running = install;
  if (install) {
    g_ota_install_complete = false;
    g_ota_install_success = false;
    g_ota_restart_at_ms = 0;
  }
  portEXIT_CRITICAL(&g_ota_update_state_mux);

  const BaseType_t created = xTaskCreatePinnedToCore(
      otaUpdateTask, "otaUpdate", 16384,
      reinterpret_cast<void*>(static_cast<uintptr_t>(install ? 1 : 0)),
      1, nullptr, 0);
  if (created != pdPASS) {
    portENTER_CRITICAL(&g_ota_update_state_mux);
    g_ota_update_task_running = false;
    g_ota_install_task_running = false;
    if (install) {
      g_ota_install_complete = true;
      g_ota_install_success = false;
    }
    portEXIT_CRITICAL(&g_ota_update_state_mux);
    PR_SERIAL.println("[OTA] Failed to start update task");
  }
#else
  (void)install;
#endif
}

void triggerModeMenuFromHold() {
  PR_SERIAL.println("[UI] Mode menu triggered (3s hold)");
  g_mode_menu_open = true;
  g_mode_menu_wait_for_release = true;
  g_mode_menu_opened_ms = millis();
  g_mode_hold_candidate = false;
  g_brightness_hold_candidate = false;
  g_mode_menu_highlight_row = currentModeMenuRow();
  g_mode_menu_tracking_touch = false;
  beginModeMenuBrightnessOverride();
  setHoldHint(HoldHintType::kNone, 0, 1);
  drawModeSelectionScreen();
}

void triggerBrightnessFromHold() {
  g_mode_hold_candidate = false;
  g_brightness_hold_candidate = false;
  g_brightness_wait_for_release = true;
  setHoldHint(HoldHintType::kNone, 0, 1);
  cycleBrightnessLevel();
}

void cycleBrightnessLevel() {
  g_brightness_level_index =
      static_cast<uint8_t>((g_brightness_level_index + 1) %
                           (sizeof(kBrightnessLevels) / sizeof(kBrightnessLevels[0])));
  const uint8_t level = kBrightnessLevels[g_brightness_level_index];
  tft.setBrightness(level);
  PR_SERIAL.printf("[UI] Brightness: %u\n", static_cast<unsigned>(level));
}

void beginModeMenuBrightnessOverride() {
  if (g_mode_menu_brightness_override) {
    return;
  }
  g_mode_menu_previous_brightness_level_index = g_brightness_level_index;
  g_mode_menu_brightness_override = true;
  tft.setBrightness(kBrightnessLevels[0]);
}

void restoreModeMenuBrightness() {
  if (!g_mode_menu_brightness_override) {
    return;
  }
  g_mode_menu_brightness_override = false;
  tft.setBrightness(
      kBrightnessLevels[g_mode_menu_previous_brightness_level_index]);
}

void refreshRadarAfterMenuClose() {
  if (!(g_radar_visible && WiFi.status() == WL_CONNECTED)) {
    return;
  }
  ui::radarDisplayDraw();
  // Let the normal polling loop handle aircraft fetching to avoid crashes
  // Don't force an immediate fetch here - just refresh the display
}

void drawModeSelectionScreen() {
  const ui::radar::DisplayMode active_mode = ui::radar::displayMode();
  const auto active_clock_style = ui::radar::clockStyle();

  constexpr float kModeMenuTitleSize = 1.35f;
  constexpr float kModeMenuRowSize = 1.2f;
  constexpr float kModeMenuCancelSize = 1.15f;
  constexpr float kModeMenuFooterSize = 0.95f;

  tft.fillScreen(tft.color565(8, 12, 16));
  tft.setTextDatum(textdatum_t::top_center);
  tft.setTextColor(tft.color565(255, 255, 255), tft.color565(8, 12, 16));
  tft.setTextSize(kModeMenuTitleSize);
  tft.drawString("Display Mode", config::kDisplayWidth / 2, 8);

  const char* labels[kModeMenuRowCount] = {
      "AUTO", "ANALOG CLOCK", "DIGITAL CLOCK", "FLIP CLOCK", "RADAR ONLY", "METAR ONLY",
      "RADAR + METAR", "BRIEFING", "LOCATIONS", "SETTINGS"};
  const uint16_t box_bg = tft.color565(26, 36, 44);
  const uint16_t box_border = tft.color565(80, 170, 220);

  for (int i = 0; i < kModeMenuRowCount; ++i) {
    const int y = kModeMenuTop + i * (kModeMenuRowH + kModeMenuRowGap);
    const bool is_highlighted = i == g_mode_menu_highlight_row;
    const bool is_active =
        (i == kModeMenuAutoRow && active_mode == ui::radar::DisplayMode::kAuto) ||
        (i == kModeMenuClockAnalogRow && active_mode == ui::radar::DisplayMode::kClock &&
         active_clock_style == ui::radar::ClockStyle::kAnalog) ||
        (i == kModeMenuClockDigitalRow && active_mode == ui::radar::DisplayMode::kClock &&
         active_clock_style == ui::radar::ClockStyle::kDigital) ||
        (i == kModeMenuClockFlipRow && active_mode == ui::radar::DisplayMode::kClock &&
         active_clock_style == ui::radar::ClockStyle::kFlip) ||
        (i == kModeMenuRadarRow && active_mode == ui::radar::DisplayMode::kRadar) ||
        (i == kModeMenuMetarRow && active_mode == ui::radar::DisplayMode::kMetar) ||
        (i == kModeMenuRadarMetarRow &&
         active_mode == ui::radar::DisplayMode::kRadarMetar);
    const uint16_t row_bg = is_highlighted
                                ? tft.color565(30, 104, 150)
                                : is_active ? tft.color565(44, 92, 36) : box_bg;
    const uint16_t row_border = is_highlighted
                                    ? tft.color565(130, 220, 255)
                                    : is_active ? tft.color565(122, 232, 102)
                                                : box_border;
    const uint16_t row_fg = is_highlighted
                                ? tft.color565(255, 255, 255)
                                : is_active ? tft.color565(232, 255, 228)
                                            : tft.color565(245, 245, 245);

    tft.fillRoundRect(kModeMenuRowX, y, kModeMenuRowW, kModeMenuRowH, 10, row_bg);
    tft.drawRoundRect(kModeMenuRowX, y, kModeMenuRowW, kModeMenuRowH, 10, row_border);
    tft.setTextDatum(textdatum_t::middle_center);
    tft.setTextColor(row_fg, row_bg);
    tft.setTextSize(kModeMenuRowSize);
    tft.drawString(labels[i], config::kDisplayWidth / 2, y + (kModeMenuRowH / 2));
  }

  const bool cancel_highlighted =
      g_mode_menu_highlight_row == kModeMenuCancelRow;
  const uint16_t cancel_bg = cancel_highlighted
                                 ? tft.color565(150, 54, 45)
                                 : tft.color565(54, 30, 30);
  const uint16_t cancel_border = cancel_highlighted
                                     ? tft.color565(255, 145, 130)
                                     : tft.color565(198, 96, 96);

  tft.fillRoundRect(kModeMenuRowX, kModeMenuCancelY, kModeMenuRowW, kModeMenuCancelH,
                    10, cancel_bg);
  tft.drawRoundRect(kModeMenuRowX, kModeMenuCancelY, kModeMenuRowW, kModeMenuCancelH,
                    10, cancel_border);
  tft.setTextDatum(textdatum_t::middle_center);
  tft.setTextColor(tft.color565(255, 214, 214), cancel_bg);
  tft.setTextSize(kModeMenuCancelSize);
  tft.drawString("CANCEL", config::kDisplayWidth / 2,
                 kModeMenuCancelY + (kModeMenuCancelH / 2));

  tft.setTextDatum(textdatum_t::bottom_center);
  tft.setTextColor(tft.color565(150, 185, 205), tft.color565(8, 12, 16));
  tft.setTextSize(kModeMenuFooterSize);
  tft.drawString("Slide to choose; release to select",
                 config::kDisplayWidth / 2, kModeMenuFooterY);
  tft.setTextSize(1);
  tft.setTextDatum(textdatum_t::top_left);
}

void drawSettingsScreen() {
  // Draw directly to main display (more reliable than sprite)
  tft.fillScreen(tft.color565(8, 12, 16));
  
  tft.setTextDatum(textdatum_t::top_center);
  tft.setTextColor(tft.color565(255, 255, 255), tft.color565(8, 12, 16));
  tft.setTextSize(1.7);
  tft.drawString("SETTINGS", config::kDisplayWidth / 2, 15);

  const uint16_t label_fg = tft.color565(200, 200, 200);
  const uint16_t toggle_fg = tft.color565(100, 200, 100);  // Green for ON
  const uint16_t toggle_off_fg = tft.color565(200, 100, 100);  // Red for OFF
  const uint16_t sync_fg = tft.color565(150, 200, 150);   // Muted green for sync
  const uint16_t box_bg = tft.color565(26, 36, 44);
  const uint16_t box_border = tft.color565(80, 170, 220);
  const uint16_t exit_border = tft.color565(200, 100, 100);  // Red for exit button

  // Night Mode Row - Split into two buttons (TALLER: 90px)
  // LEFT: ON/OFF toggle button (x=70-160, y=60-150)
  // RIGHT: EDIT TIMES button (x=170-410, y=60-150)
  
  // NM Toggle button (left)
  tft.fillRoundRect(70, 60, 85, 90, 8, box_bg);
  tft.drawRoundRect(70, 60, 85, 90, 8, box_border);
  tft.setTextDatum(textdatum_t::middle_center);
  tft.setTextColor(label_fg, box_bg);
  tft.setTextSize(0.85);
  tft.drawString("NM", 112, 95);
  
  bool nm_enabled = ui::radar::nightModeEnabled();
  uint16_t nm_status_color = nm_enabled ? toggle_fg : toggle_off_fg;
  const char* nm_toggle_text = nm_enabled ? "ON" : "OFF";
  tft.setTextColor(nm_status_color, box_bg);
  tft.setTextSize(1.275);
  tft.drawString(nm_toggle_text, 112, 115);
  
  // NM Edit Times button (right)
  tft.fillRoundRect(170, 60, 240, 90, 8, box_bg);
  tft.drawRoundRect(170, 60, 240, 90, 8, box_border);
  tft.setTextDatum(textdatum_t::middle_left);
  tft.setTextColor(label_fg, box_bg);
  tft.setTextSize(1.275);
  tft.drawString("START", 180, 85);
  
  const char* nm_start = ui::radar::nightModeStart();
  tft.setTextColor(tft.color565(200, 255, 100), box_bg);  // Yellow for start times
  tft.setTextSize(1.275);
  tft.drawString(nm_start, 260, 85);
  
  tft.setTextDatum(textdatum_t::middle_left);
  tft.setTextColor(label_fg, box_bg);
  tft.setTextSize(1.275);
  tft.drawString("END", 180, 120);
  
  const char* nm_end = ui::radar::nightModeEnd();
  tft.setTextColor(tft.color565(100, 255, 200), box_bg);  // Cyan for end times
  tft.setTextSize(1.275);
  tft.drawString(nm_end, 260, 120);

  // Alarm Row - Split into two buttons (TALLER: 90px)
  // LEFT: ON/OFF toggle button (x=70-160, y=160-250)
  // RIGHT: EDIT TIME button (x=170-410, y=160-250)
  
  // Alarm Toggle button (left)
  tft.fillRoundRect(70, 160, 85, 90, 8, box_bg);
  tft.drawRoundRect(70, 160, 85, 90, 8, box_border);
  tft.setTextDatum(textdatum_t::middle_center);
  tft.setTextColor(label_fg, box_bg);
  tft.setTextSize(0.85);
  tft.drawString("ALARM", 112, 195);
  
  bool alarm_enabled = ui::radar::alarmEnabled();
  uint16_t alarm_status_color = alarm_enabled ? toggle_fg : toggle_off_fg;
  const char* alarm_toggle_text = alarm_enabled ? "ON" : "OFF";
  tft.setTextColor(alarm_status_color, box_bg);
  tft.setTextSize(1.275);
  tft.drawString(alarm_toggle_text, 112, 215);
  
  // Alarm Edit Time button (right)
  tft.fillRoundRect(170, 160, 240, 90, 8, box_bg);
  tft.drawRoundRect(170, 160, 240, 90, 8, box_border);
  tft.setTextDatum(textdatum_t::middle_left);
  tft.setTextColor(label_fg, box_bg);
  tft.setTextSize(1.275);
  tft.drawString("TIME", 180, 195);

  const char* alarm_time = ui::radar::alarmTime();
  tft.setTextColor(tft.color565(100, 255, 100), box_bg);  // Green for time
  tft.setTextSize(1.275);
  tft.drawString(alarm_time, 260, 195);

  // Sync Status - just text, no box
  // y=290
  bool time_synced = timeSync_isSynced();
  const char* sync_status = time_synced ? "TIME SYNC: SYNCED" : "TIME SYNC: PENDING";
  tft.setTextDatum(textdatum_t::top_center);
  tft.setTextColor(sync_fg, tft.color565(8, 12, 16));
  tft.drawString(sync_status, config::kDisplayWidth / 2, 290);

  // Exit Button - 50px tall, width (70-410)
  // y=360-410, center at y=385
  tft.fillRoundRect(70, 360, 340, 50, 10, box_bg);
  tft.drawRoundRect(70, 360, 340, 50, 10, exit_border);
  tft.setTextDatum(textdatum_t::middle_center);
  tft.setTextColor(exit_border, box_bg);
  tft.setTextSize(1.275);
  tft.drawString("EXIT", config::kDisplayWidth / 2, 385);
  tft.setTextSize(0.85);
  tft.setTextDatum(textdatum_t::top_left);
  
  // Draw a large circle around the last tap position for visual feedback (visible for 300ms after tap)
  unsigned long now_ms = millis();
  if (g_settings_last_tap_x >= 0 && g_settings_last_tap_y >= 0 && (now_ms - g_settings_last_tap_time_ms) < 300) {
    const uint16_t circle_color = tft.color565(100, 200, 255);  // Bright cyan
    tft.drawCircle(g_settings_last_tap_x, g_settings_last_tap_y, 60, circle_color);
    tft.drawCircle(g_settings_last_tap_x, g_settings_last_tap_y, 55, circle_color);
    // Draw crosshair
    tft.drawLine(g_settings_last_tap_x - 40, g_settings_last_tap_y, g_settings_last_tap_x + 40, g_settings_last_tap_y, circle_color);
    tft.drawLine(g_settings_last_tap_x, g_settings_last_tap_y - 40, g_settings_last_tap_x, g_settings_last_tap_y + 40, circle_color);
  }
}

bool settingsRowFromPoint(int x, int y, int* out_row) {
  if (out_row == nullptr) {
    return false;
  }
  
  // Check if in NM toggle (left button): x=70-160, y=60-150
  if (x >= 70 && x <= 160 && y >= 60 && y <= 150) {
    *out_row = 0;  // NM toggle
    return true;
  }
  
  // Check if in NM edit (right button): x=170-410, y=60-150
  if (x >= 170 && x <= 410 && y >= 60 && y <= 150) {
    *out_row = 1;  // NM edit times
    return true;
  }
  
  // Check if in Alarm toggle (left button): x=70-160, y=160-250
  if (x >= 70 && x <= 160 && y >= 160 && y <= 250) {
    *out_row = 2;  // Alarm toggle
    return true;
  }
  
  // Check if in Alarm edit (right button): x=170-410, y=160-250
  if (x >= 170 && x <= 410 && y >= 160 && y <= 250) {
    *out_row = 3;  // Alarm edit time
    return true;
  }
  
  // Check if in Exit button: x=70-410, y=360-410
  if (x >= 70 && x <= 410 && y >= 360 && y <= 410) {
    *out_row = 4;  // Exit
    return true;
  }
  
  return false;
}

void toggleNightMode() {
  bool current = ui::radar::nightModeEnabled();
  ui::radar::setNightModeEnabled(!current);
}

void toggleAlarm() {
  bool current = ui::radar::alarmEnabled();
  ui::radar::setAlarmEnabled(!current);
}

int modeMenuRowFromPoint(int x, int y) {
  if (x < kModeMenuRowX || x > kModeMenuRowX + kModeMenuRowW) {
    return -1;
  }
  for (int row = 0; row < kModeMenuRowCount; ++row) {
    const int y0 = kModeMenuTop + row * (kModeMenuRowH + kModeMenuRowGap);
    if (y >= y0 && y <= y0 + kModeMenuRowH) {
      return row;
    }
  }
  return -1;
}

bool modeCancelFromPoint(int x, int y) {
  const int cancel_y0 = kModeMenuCancelY;
  const int cancel_y1 = cancel_y0 + kModeMenuCancelH;
  const int cancel_x0 = kModeMenuRowX;
  const int cancel_x1 = kModeMenuRowX + kModeMenuRowW;
  return x >= cancel_x0 && x <= cancel_x1 && y >= cancel_y0 && y <= cancel_y1;
}

void applyDisplayModeAndClose(ui::radar::DisplayMode mode,
                              bool set_clock_style,
                              bool clock_digital) {
  if (set_clock_style) {
    ui::radar::setClockDigitalModeEnabled(clock_digital);
  }
  ui::radar::clearSwipeDisplayOverride();
  ui::radar::setDisplayMode(mode);
  g_mode_menu_open = false;
  g_mode_menu_wait_for_release = false;
  g_mode_menu_opened_ms = 0;
  g_mode_menu_highlight_row = -1;
  g_mode_menu_tracking_touch = false;
  restoreModeMenuBrightness();
  refreshRadarAfterMenuClose();
}

void enterSettingsView() {
  restoreModeMenuBrightness();
  g_settings_view_active = true;
  g_mode_menu_open = false;
  g_mode_menu_wait_for_release = false;
  g_mode_menu_opened_ms = 0;
  g_mode_menu_highlight_row = -1;
  g_mode_menu_tracking_touch = false;
  g_settings_last_tap_x = -1;  // Reset tap feedback
  g_settings_last_tap_y = -1;
  g_settings_last_tap_time_ms = 0;
  drawSettingsScreen();  // Draw initial screen
  PR_SERIAL.println("[UI] Entered settings view");
}

void exitSettingsView() {
  g_settings_view_active = false;
  g_settings_editing_time = false;
  g_settings_editing_field = -1;
  g_settings_last_tap_x = -1;
  g_settings_last_tap_y = -1;
  g_settings_last_tap_time_ms = 0;
  g_settings_needs_redraw = false;
  refreshRadarAfterMenuClose();
}

void saveTimePickerSelection() {
  // Save the selected time based on the editing field
  
  PR_SERIAL.printf("[Settings] Saving time for field %d\n", g_settings_editing_field);
  
  if (g_settings_editing_field == 0) {
    // Night Mode - save both start and end times
    // First sync the currently-editing time back to the buffers
    if (g_settings_nm_selected_time == 0) {
      g_settings_nm_start_hours = g_settings_edit_hours;
      g_settings_nm_start_mins = g_settings_edit_mins;
    } else {
      g_settings_nm_end_hours = g_settings_edit_hours;
      g_settings_nm_end_mins = g_settings_edit_mins;
    }
    
    // Now save both times
    char start_time[6], end_time[6];
    snprintf(start_time, sizeof(start_time), "%02d:%02d", g_settings_nm_start_hours, g_settings_nm_start_mins);
    snprintf(end_time, sizeof(end_time), "%02d:%02d", g_settings_nm_end_hours, g_settings_nm_end_mins);
    
    ui::radar::saveNightModeFromPortal(
      ui::radar::nightModeEnabled() ? "on" : "off",
      start_time,
      end_time
    );
    PR_SERIAL.printf("[Settings] Saved Night Mode: start=%s, end=%s\n", start_time, end_time);
  } else if (g_settings_editing_field == 2) {
    // Alarm time
    char alarm_time[6];
    snprintf(alarm_time, sizeof(alarm_time), "%02d:%02d", g_settings_edit_hours, g_settings_edit_mins);
    ui::radar::saveAlarmFromPortal(
      ui::radar::alarmEnabled() ? "on" : "off",
      alarm_time
    );
    PR_SERIAL.printf("[Settings] Saved Alarm time: %s\n", alarm_time);
  }
}


void drawTimePickerDial() {
  // Draw time picker with hybrid dial+ring approach - SWAPPED
  // Inner dial: minutes (0, 5, 10... 55) as circles around center
  // Outer ring: hours (0-23 as circles around dial)
  
  tft.fillScreen(tft.color565(8, 12, 16));
  
  const int cx = config::kDisplayWidth / 2;   // 240
  const int cy = 210;  // Shifted down slightly
  const int min_radius = 115;   // Inner: minutes (LARGER)
  const int hour_radius = 185;  // Outer: hours (LARGER)
  
  const uint16_t min_color = tft.color565(100, 255, 200);    // Cyan for minutes
  const uint16_t hour_color = tft.color565(200, 255, 100);   // Yellow for hours
  const uint16_t selected_color = tft.color565(255, 100, 100); // Red for selected
  const uint16_t grey_color = tft.color565(100, 100, 100);   // Grey for inactive
  
  // Draw minute dial (inner circle: 0, 5, 10... 55 at top=0, right=15, bottom=30, left=45)
  for (int m = 0; m < 60; m += 5) {
    float angle = (m / 60.0) * 2 * M_PI - M_PI / 2;  // 0 at top, clockwise
    int x = cx + (int)(min_radius * cos(angle));
    int y = cy + (int)(min_radius * sin(angle));
    
    uint16_t color = (m == g_settings_edit_mins) ? selected_color : min_color;
    tft.fillCircle(x, y, 14, color);  // BIGGER circles for minutes (was 12)
    
    // Draw minute number - dark text for visibility
    char min_str[3];
    snprintf(min_str, sizeof(min_str), "%02d", m);
    tft.setTextDatum(textdatum_t::middle_center);
    tft.setTextColor(tft.color565(8, 12, 16), color);  // Dark text on colored background
    tft.setTextSize(0.85);
    tft.drawString(min_str, x, y);
  }
  
  // Draw hour ring (outer circle: 24 hours distributed around)
  for (int h = 0; h < 24; h++) {
    float angle = (h / 24.0) * 2 * M_PI - M_PI / 2;  // 0 at top, clockwise
    int x = cx + (int)(hour_radius * cos(angle));
    int y = cy + (int)(hour_radius * sin(angle));
    
    uint16_t color = (h == g_settings_edit_hours) ? selected_color : hour_color;
    tft.fillCircle(x, y, 13, color);  // BIGGER circles for hours (was 11)
    
    // Draw hour number - dark text for visibility
    char hour_str[3];
    snprintf(hour_str, sizeof(hour_str), "%02d", h);
    tft.setTextDatum(textdatum_t::middle_center);
    tft.setTextColor(tft.color565(8, 12, 16), color);  // Dark text on colored background
    tft.setTextSize(0.85);
    tft.drawString(hour_str, x, y);
  }
  
  // Draw time displays at CENTER - layout depends on picker type
  if (g_settings_editing_field == 0) {
    // Night Mode picker with START/END times - STACKED VERTICALLY
    // Draw START time (above center)
    tft.setTextSize(0.85);
    const int time_y_above = 150;  // Above center
    const int time_y_below = 270;  // Below center
    
    // START label (above)
    tft.setTextDatum(textdatum_t::bottom_center);
    tft.setTextColor(g_settings_nm_selected_time == 0 ? hour_color : grey_color, tft.color565(8, 12, 16));
    tft.drawString("START", cx, time_y_above - 5);
    
    // START time display (above)
    tft.setTextSize(g_settings_nm_selected_time == 0 ? 1.7 : 0.85);  // Bold when selected
    tft.setTextDatum(textdatum_t::top_center);
    uint16_t start_color = g_settings_nm_selected_time == 0 ? hour_color : grey_color;
    tft.setTextColor(start_color, tft.color565(8, 12, 16));
    char start_time[6];
    snprintf(start_time, sizeof(start_time), "%02d:%02d", g_settings_nm_start_hours, g_settings_nm_start_mins);
    tft.drawString(start_time, cx, time_y_above + 2);
    
    // END label (below)
    tft.setTextSize(0.85);
    tft.setTextDatum(textdatum_t::bottom_center);
    tft.setTextColor(g_settings_nm_selected_time == 1 ? min_color : grey_color, tft.color565(8, 12, 16));
    tft.drawString("END", cx, time_y_below - 5);
    
    // END time display (below)
    tft.setTextSize(g_settings_nm_selected_time == 1 ? 1.7 : 0.85);  // Bold when selected
    tft.setTextDatum(textdatum_t::top_center);
    uint16_t end_color = g_settings_nm_selected_time == 1 ? min_color : grey_color;
    tft.setTextColor(end_color, tft.color565(8, 12, 16));
    char end_time[6];
    snprintf(end_time, sizeof(end_time), "%02d:%02d", g_settings_nm_end_hours, g_settings_nm_end_mins);
    tft.drawString(end_time, cx, time_y_below + 2);
    
  } else {
    // Alarm picker with single time (original layout)
    tft.setTextSize(2.55);
    // Draw HH in yellow (hour ring color)
    tft.setTextDatum(textdatum_t::middle_right);
    tft.setTextColor(hour_color, tft.color565(8, 12, 16));
    char hour_display[3];
    snprintf(hour_display, sizeof(hour_display), "%02d", g_settings_edit_hours);
    tft.drawString(hour_display, cx - 10, cy);
    
    // Draw colon in gray
    tft.setTextDatum(textdatum_t::middle_center);
    tft.setTextColor(grey_color, tft.color565(8, 12, 16));
    tft.drawString(":", cx, cy);
    
    // Draw MM in cyan (minute ring color)
    tft.setTextDatum(textdatum_t::middle_left);
    tft.setTextColor(min_color, tft.color565(8, 12, 16));
    char min_display[3];
    snprintf(min_display, sizeof(min_display), "%02d", g_settings_edit_mins);
    tft.drawString(min_display, cx + 10, cy);
  }
  
  // Draw Back and Save buttons at bottom (TOUCH EDGES IN CENTER)
  const int btn_y = 415;
  const int btn_h = 35;
  const int btn_w = 95;
  const uint16_t btn_bg = tft.color565(26, 36, 44);
  const uint16_t cancel_border = tft.color565(200, 100, 100);
  const uint16_t save_border = tft.color565(100, 200, 100);
  
  // Back button (left) - x: 145-240 (right edge at center)
  tft.fillRoundRect(145, btn_y, btn_w, btn_h, 6, btn_bg);
  tft.drawRoundRect(145, btn_y, btn_w, btn_h, 6, cancel_border);
  tft.setTextDatum(textdatum_t::middle_center);
  tft.setTextColor(cancel_border, btn_bg);
  tft.setTextSize(0.85);
  tft.drawString("BACK", 192, btn_y + btn_h/2);
  
  // Save button (right) - x: 240-335 (left edge at center)
  tft.fillRoundRect(240, btn_y, btn_w, btn_h, 6, btn_bg);
  tft.drawRoundRect(240, btn_y, btn_w, btn_h, 6, save_border);
  tft.setTextColor(save_border, btn_bg);
  tft.setTextSize(0.85);
  tft.drawString("SAVE", 287, btn_y + btn_h/2);
}

void closeModeMenuWithoutChange() {
  g_mode_menu_open = false;
  g_mode_menu_wait_for_release = false;
  g_mode_menu_opened_ms = 0;
  g_mode_menu_highlight_row = -1;
  g_mode_menu_tracking_touch = false;
  restoreModeMenuBrightness();
  refreshRadarAfterMenuClose();
}

bool handleModeTouchUi() {
  hardware::touch::Point p{};
  bool down = false;
  const bool touch_ok = hardware::touch::readState(&p, &down);
  
  // Handle alarm mute/stop first if alarm is active, but require a tap event
  // to avoid noise or stale touch-down states immediately canceling the alarm.
  if (ui::radar::isAlarmActive()) {
    hardware::touch::Point alarm_tap{};
    if (hardware::touch::readTap(&alarm_tap)) {
      const int touch_y = static_cast<int>(alarm_tap.y);
      if (touch_y < 240) {
      // Upper half - mute alarm
        ui::radar::muteAlarm();
        PR_SERIAL.println("Alarm muted");
      } else {
      // Lower half - stop alarm
        ui::radar::stopAlarm();
        PR_SERIAL.println("Alarm stopped");
      }
      g_mode_touch_was_down = down;
      return true;
    }
  }
  
  if (!touch_ok) {
    g_range_hold_candidate = false;
    if (!g_mode_menu_open) {
      const unsigned long now_ms = millis();
      if (g_mode_hold_candidate &&
          (now_ms - g_mode_hold_start_ms) >= kModeHoldMs &&
          (now_ms - g_mode_last_down_ms) <= kHoldTriggerDebounceMs) {
        triggerModeMenuFromHold();
        g_mode_touch_was_down = false;
        return true;
      }
      if (g_brightness_hold_candidate &&
          (now_ms - g_brightness_hold_start_ms) >= kBrightnessHoldMs &&
          (now_ms - g_mode_last_down_ms) <= kHoldTriggerDebounceMs) {
        triggerBrightnessFromHold();
        g_mode_touch_was_down = false;
        return true;
      }

      // Ignore brief read glitches during hold detection.
      if ((g_mode_hold_candidate || g_brightness_hold_candidate) &&
          millis() - g_mode_last_down_ms <= kModeLiftGraceMs) {
        return true;
      }
      g_mode_hold_candidate = false;
      g_brightness_hold_candidate = false;
      setHoldHint(HoldHintType::kNone, 0, 1);
      g_mode_touch_was_down = false;
      return false;
    }
    return true;
  }

  if (down) {
    g_mode_last_down_ms = millis();
  }

  if (g_range_wait_for_release) {
    setHoldHint(HoldHintType::kNone, 0, 1);
    if (!down) {
      g_range_wait_for_release = false;
    }
    g_mode_touch_was_down = down;
    return true;
  }

  if (g_mode_menu_open) {
    setHoldHint(HoldHintType::kNone, 0, 1);
    if (g_mode_menu_wait_for_release) {
      if (!down) {
        g_mode_menu_wait_for_release = false;
        g_mode_menu_tracking_touch = false;
      }
      g_mode_touch_was_down = down;
      return true;
    }

    if (down) {
      int selection = modeMenuRowFromPoint(static_cast<int>(p.x),
                                           static_cast<int>(p.y));
      if (modeCancelFromPoint(static_cast<int>(p.x), static_cast<int>(p.y))) {
        selection = kModeMenuCancelRow;
      }
      g_mode_menu_tracking_touch = true;
      if (selection != g_mode_menu_highlight_row) {
        g_mode_menu_highlight_row = selection;
        drawModeSelectionScreen();
      }
      g_mode_touch_was_down = true;
      return true;
    }

    if (!g_mode_menu_tracking_touch) {
      g_mode_touch_was_down = false;
      return true;
    }

    g_mode_menu_tracking_touch = false;
    const int selected_row = g_mode_menu_highlight_row;
    g_mode_touch_was_down = false;
    hardware::touch::SwipeGesture ignored_menu_swipe =
        hardware::touch::SwipeGesture::kNone;
    hardware::touch::readSwipe(&ignored_menu_swipe);
    PR_SERIAL.printf("[UI] Mode menu selection released: %d\n", selected_row);
    if (selected_row == kModeMenuCancelRow) {
      closeModeMenuWithoutChange();
    } else if (selected_row == kModeMenuSettingsRow) {
      enterSettingsView();
    } else if (selected_row == kModeMenuBriefingRow) {
      closeModeMenuWithoutChange();
      ui::radarDisplayShowAirportBriefing();
    } else if (selected_row == kModeMenuLocationsRow) {
      closeModeMenuWithoutChange();
      ui::radarDisplayShowLocationPicker();
    } else {
      switch (selected_row) {
        case kModeMenuAutoRow:
          applyDisplayModeAndClose(ui::radar::DisplayMode::kAuto, false, false);
          break;
        case kModeMenuClockAnalogRow:
          applyDisplayModeAndClose(ui::radar::DisplayMode::kClock, true, false);
          break;
        case kModeMenuClockDigitalRow:
          applyDisplayModeAndClose(ui::radar::DisplayMode::kClock, true, true);
          break;
        case kModeMenuClockFlipRow:
          ui::radar::setClockStyle(ui::radar::ClockStyle::kFlip);
          applyDisplayModeAndClose(ui::radar::DisplayMode::kClock, false, false);
          break;
        case kModeMenuRadarRow:
          applyDisplayModeAndClose(ui::radar::DisplayMode::kRadar, false, false);
          break;
        case kModeMenuMetarRow:
          applyDisplayModeAndClose(ui::radar::DisplayMode::kMetar, false, false);
          break;
        case kModeMenuRadarMetarRow:
          applyDisplayModeAndClose(ui::radar::DisplayMode::kRadarMetar, false, false);
          break;
        default:
          break;
      }
    }
    return true;
  }

  // Handle settings view touches
  if (g_settings_view_active && !g_settings_editing_time) {
    setHoldHint(HoldHintType::kNone, 0, 1);
    
    // Continuously check for tap events while in settings (readTap handles the state machine)
    hardware::touch::Point tap{};
    if (hardware::touch::readTap(&tap)) {
      PR_SERIAL.printf("[UI] Settings tap detected at (%d, %d)\n", tap.x, tap.y);
      g_settings_last_tap_x = tap.x;  // Record tap position for visual feedback circle
      g_settings_last_tap_y = tap.y;
      g_settings_last_tap_time_ms = millis();
      int row = -1;
      if (settingsRowFromPoint(tap.x, tap.y, &row)) {
        PR_SERIAL.printf("[UI] Tap in settings row %d\n", row);
        if (row == 0) {
          // NM Toggle button - toggle on/off
          PR_SERIAL.println("[UI] NM toggle button tapped");
          bool current = ui::radar::nightModeEnabled();
          ui::radar::setNightModeEnabled(!current);
          g_settings_needs_redraw = true;
          
        } else if (row == 1) {
          // NM Edit button - enter time picker for start/end times
          PR_SERIAL.println("[UI] NM edit button tapped - entering time picker");
          
          // Load both start and end times into buffers
          const char* nm_start = ui::radar::nightModeStart();
          const char* nm_end = ui::radar::nightModeEnd();
          
          sscanf(nm_start, "%d:%d", &g_settings_nm_start_hours, &g_settings_nm_start_mins);
          sscanf(nm_end, "%d:%d", &g_settings_nm_end_hours, &g_settings_nm_end_mins);
          
          // Start editing START time by default
          g_settings_nm_selected_time = 0;
          g_settings_edit_hours = g_settings_nm_start_hours;
          g_settings_edit_mins = g_settings_nm_start_mins;
          
          g_settings_editing_time = true;
          g_settings_editing_field = 0;  // 0=NM (both start and end)
          g_settings_needs_redraw = true;
          
        } else if (row == 2) {
          // Alarm Toggle button - toggle on/off
          PR_SERIAL.println("[UI] Alarm toggle button tapped");
          bool current = ui::radar::alarmEnabled();
          ui::radar::setAlarmEnabled(!current);
          g_settings_needs_redraw = true;
          
        } else if (row == 3) {
          // Alarm Edit button - enter time picker for alarm time
          PR_SERIAL.println("[UI] Alarm edit button tapped - entering time picker");
          const char* alarm_time = ui::radar::alarmTime();
          if (sscanf(alarm_time, "%d:%d", &g_settings_edit_hours, &g_settings_edit_mins) == 2) {
            g_settings_editing_time = true;
            g_settings_editing_field = 2;  // 2=Alarm
            g_settings_needs_redraw = true;
          }
          
        } else if (row == 4) {
          // Exit button tapped
          PR_SERIAL.println("[UI] EXIT button tapped, exiting settings");
          exitSettingsView();
          g_mode_touch_was_down = false;
          return true;
        }
      } else {
        PR_SERIAL.printf("[UI] Tap outside settings rows (%d, %d)\n", tap.x, tap.y);
        g_settings_needs_redraw = true;
      }
    }
    
    g_mode_touch_was_down = down;
    return true;
  }
  
  // Handle time picker touches
  if (g_settings_view_active && g_settings_editing_time) {
    setHoldHint(HoldHintType::kNone, 0, 1);
    
    hardware::touch::Point tap{};
    if (hardware::touch::readTap(&tap)) {
      PR_SERIAL.printf("[UI] Time picker tap at (%d, %d)\n", tap.x, tap.y);
      
      const int cx = config::kDisplayWidth / 2;
      const int cy = 210;
      const int min_radius = 90;
      const int hour_radius = 155;
      
      int dx = tap.x - cx;
      int dy = tap.y - cy;
      int dist = (int)sqrt(dx*dx + dy*dy);
      
      // Back button: x in 145-240, y > 415
      if (tap.y > 415 && tap.x >= 145 && tap.x <= 240) {
        PR_SERIAL.println("[UI] Time picker BACK tapped");
        g_settings_editing_time = false;
        g_settings_editing_field = -1;
        g_settings_needs_redraw = true;
        return true;
      }
      
      // Save button: x in 240-335, y > 415
      if (tap.y > 415 && tap.x >= 240 && tap.x <= 335) {
        PR_SERIAL.printf("[UI] Time picker SAVE tapped - %02d:%02d\n", g_settings_edit_hours, g_settings_edit_mins);
        saveTimePickerSelection();
        g_settings_editing_time = false;
        g_settings_editing_field = -1;
        g_settings_needs_redraw = true;
        return true;
      }
      
      // START/END time selection for NM picker (VERTICALLY STACKED)
      if (g_settings_editing_field == 0) {
        // START time: above center, y ~150
        if (tap.y >= 135 && tap.y <= 180 && tap.x >= 180 && tap.x <= 300 && g_settings_nm_selected_time != 0) {
          PR_SERIAL.println("[UI] NM START time tapped");
          g_settings_nm_selected_time = 0;
          g_settings_edit_hours = g_settings_nm_start_hours;
          g_settings_edit_mins = g_settings_nm_start_mins;
          g_settings_needs_redraw = true;
          return true;
        }
        
        // END time: below center, y ~270
        if (tap.y >= 255 && tap.y <= 300 && tap.x >= 180 && tap.x <= 300 && g_settings_nm_selected_time != 1) {
          PR_SERIAL.println("[UI] NM END time tapped");
          g_settings_nm_selected_time = 1;
          g_settings_edit_hours = g_settings_nm_end_hours;
          g_settings_edit_mins = g_settings_nm_end_mins;
          g_settings_needs_redraw = true;
          return true;
        }
      }
      
      // Minute dial (inner): distance ~90px
      if (dist >= 55 && dist <= 125) {
        float angle = atan2(dy, dx) + M_PI / 2;  // Add 90 degrees to shift 0 to top
        if (angle < 0) angle += 2 * M_PI;
        int min = (int)((angle / (2 * M_PI)) * 60) % 60;
        min = (min / 5) * 5;  // Round to nearest 5-minute mark
        g_settings_edit_mins = min;
        
        // Sync to NM buffer if editing NM
        if (g_settings_editing_field == 0) {
          if (g_settings_nm_selected_time == 0) {
            g_settings_nm_start_mins = min;
          } else {
            g_settings_nm_end_mins = min;
          }
        }
        
        PR_SERIAL.printf("[UI] Minute selected: %d\n", min);
        g_settings_needs_redraw = true;
        return true;
      }
      
      // Hour ring (outer): distance ~155px
      if (dist >= 125 && dist <= 185) {
        float angle = atan2(dy, dx) + M_PI / 2;  // Add 90 degrees to shift 0 to top
        if (angle < 0) angle += 2 * M_PI;
        int hour = (int)((angle / (2 * M_PI)) * 24) % 24;
        g_settings_edit_hours = hour;
        
        // Sync to NM buffer if editing NM
        if (g_settings_editing_field == 0) {
          if (g_settings_nm_selected_time == 0) {
            g_settings_nm_start_hours = hour;
          } else {
            g_settings_nm_end_hours = hour;
          }
        }
        
        PR_SERIAL.printf("[UI] Hour selected: %d\n", hour);
        g_settings_needs_redraw = true;
        return true;
      }
    }
    
    g_mode_touch_was_down = down;
    return true;
  }

  if (g_brightness_wait_for_release) {
    setHoldHint(HoldHintType::kNone, 0, 1);
    if (!down) {
      g_brightness_wait_for_release = false;
    }
    g_mode_touch_was_down = down;
    return true;
  }

  if (!g_showing_ip_screen && !g_mode_menu_open) {
    if (down && !g_mode_touch_was_down) {
      if (pointInRangeTouchZone(static_cast<int>(p.x), static_cast<int>(p.y))) {
        g_range_hold_candidate = true;
        g_range_hold_start_ms = millis();
      } else {
        g_range_hold_candidate = false;
      }
    }

    if (down && g_range_hold_candidate) {
      const unsigned long held_ms = millis() - g_range_hold_start_ms;
      if (held_ms >= kRangeHoldMs) {
        g_range_hold_candidate = false;
        g_range_wait_for_release = true;
        g_mode_hold_candidate = false;
        g_brightness_hold_candidate = false;
        setHoldHint(HoldHintType::kNone, 0, 1);
        onRangeTap();
        g_mode_touch_was_down = down;
        return true;
      }

      // Don't consume early center touches; allow normal tap selection unless
      // the hold action actually triggers.
      g_mode_touch_was_down = down;
      return false;
    }

    if (!down) {
      g_range_hold_candidate = false;
    }
  }

  if (!g_showing_ip_screen) {
    if (down && !g_mode_touch_was_down) {
      const int tap_x = static_cast<int>(p.x);
      const int tap_y = static_cast<int>(p.y);
      const int mid_x = config::kDisplayWidth / 2;
      const int mid_y = config::kDisplayHeight / 2;
      
      g_mode_hold_candidate = (tap_y <= kModeHoldZoneMaxY);
      g_brightness_hold_candidate =
          (tap_y >= kBrightnessHoldZoneMinY);
      
      g_mode_hold_start_ms = millis();
      g_brightness_hold_start_ms = millis();
    }

    if (down && g_mode_hold_candidate) {
      const unsigned long held_ms = millis() - g_mode_hold_start_ms;
      if (held_ms >= kHoldHintStartMs) {
        setHoldHint(HoldHintType::kMode, held_ms, kModeHoldMs);
      } else {
        setHoldHint(HoldHintType::kNone, 0, 1);
      }
      if (held_ms >= kModeHoldMs) {
        triggerModeMenuFromHold();
        g_mode_touch_was_down = down;
        return true;
      }
      g_mode_touch_was_down = down;
      return false;
    }

    if (down && g_brightness_hold_candidate) {
      const unsigned long held_ms = millis() - g_brightness_hold_start_ms;
      if (held_ms >= kHoldHintStartMs) {
        setHoldHint(HoldHintType::kBrightness, held_ms, kBrightnessHoldMs);
      } else {
        setHoldHint(HoldHintType::kNone, 0, 1);
      }
      if (held_ms >= kBrightnessHoldMs) {
        triggerBrightnessFromHold();
        g_mode_touch_was_down = down;
        return true;
      }
      g_mode_touch_was_down = down;
      return false;
    }
  }

  if (!down) {
    const unsigned long now_ms = millis();
    if (g_mode_hold_candidate &&
        (now_ms - g_mode_hold_start_ms) >= kModeHoldMs &&
        (now_ms - g_mode_last_down_ms) <= kHoldTriggerDebounceMs) {
      triggerModeMenuFromHold();
      g_mode_touch_was_down = down;
      return true;
    }
    if (g_brightness_hold_candidate &&
        (now_ms - g_brightness_hold_start_ms) >= kBrightnessHoldMs &&
        (now_ms - g_mode_last_down_ms) <= kHoldTriggerDebounceMs) {
      triggerBrightnessFromHold();
      g_mode_touch_was_down = down;
      return true;
    }
  }

  if (!down && (!g_mode_hold_candidate ||
                (millis() - g_mode_last_down_ms > kModeLiftGraceMs))) {
    g_mode_hold_candidate = false;
    g_brightness_hold_candidate = false;
    g_range_hold_candidate = false;
    setHoldHint(HoldHintType::kNone, 0, 1);
  }
  g_mode_touch_was_down = down;
  return false;
}

void showRadarIfConnected() {
  if (WiFi.status() != WL_CONNECTED) {
    g_radar_visible = false;
    return;
  }
  // Force display mode to match the saved setting to prevent mode drift
  const auto mode = ui::radar::displayMode();
  if (mode == ui::radar::DisplayMode::kRadar) {
    ui::radar::setDisplayMode(ui::radar::DisplayMode::kRadar);
  } else if (mode == ui::radar::DisplayMode::kClock) {
    ui::radar::setDisplayMode(ui::radar::DisplayMode::kClock);
  } else if (mode == ui::radar::DisplayMode::kMetar) {
    ui::radar::setDisplayMode(ui::radar::DisplayMode::kMetar);
  } else if (mode == ui::radar::DisplayMode::kRadarMetar) {
    ui::radar::setDisplayMode(ui::radar::DisplayMode::kRadarMetar);
  } else {
    ui::radar::setDisplayMode(ui::radar::DisplayMode::kAuto);
  }
  ui::radarDisplayDraw();
  g_radar_visible = true;
}

void onRangeTap() {
  ui::radar::rangeNext();
  ui::radarDisplayTriggerRangeFlash();
  char range_label[12];
  ui::radar::formatCurrentRing3Label(range_label, sizeof(range_label));
  PR_SERIAL.printf("Range: %s (outer ~%.0f km)\n", range_label,
                ui::radar::rangeCurrent().outer_km);

  if (g_radar_visible && WiFi.status() == WL_CONNECTED) {
    ui::radarDisplayDraw();
  }
}

void handleBootButton() {
  bootButtonPollLongPress();
  if (bootButtonConsumeDoubleClick() && !g_showing_ip_screen && WiFi.status() == WL_CONNECTED) {
    g_showing_ip_screen = true;
    statusScreenIPAddressBegin();
  } else if (bootButtonConsumeTap() && !g_showing_ip_screen) {
    if (g_mode_menu_open) {
      closeModeMenuWithoutChange();
    }
    onRangeTap();
  }
}

void fetchAndDrawAircraft() {
  if (!fetchAircraftDataOnly(true)) {
    return;
  }

  // Refresh on both success and failure. On failure we keep cached aircraft,
  // which prevents the UI from appearing stuck in clock mode.
  ui::radarDisplayRefreshAircraft();

  handleBootButton();
}

bool fetchAircraftDataOnly(bool tick_second_marker) {
  // Recheck the saved mode in the worker in case it changed after scheduling.
  if (ui::radar::clockOnlyModeEnabled() || wifiPortalActive()) {
    return false;
  }

  // Keep second marker responsive even if network fetch stalls briefly.
  if (tick_second_marker) {
    ui::radarDisplayTickSecondMarker();
  }

  const float fetch_km = ui::radar::fetchRadiusKm();
  double center_lat = 0.0;
  double center_lon = 0.0;
  services::location::displayPosition(&center_lat, &center_lon);
  const bool ok =
      services::adsb::fetchUpdate(center_lat, center_lon, fetch_km);

  // Refresh marker again immediately after fetch in case the call blocked.
  if (tick_second_marker) {
    ui::radarDisplayTickSecondMarker();
  }
  return ok;
}

void adsbPollWork() {
  // Existing cooperative network work.
  wifiLoop();
  // Also service the second marker while HTTP/TLS retries are in progress.
  ui::radarDisplayTickSecondMarker();
}

void adsbBackgroundPollWork() {
  delay(0);
}

#if defined(ESP32)
void adsbFetchTask(void*) {
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

    portENTER_CRITICAL(&g_adsb_fetch_state_mux);
    g_adsb_fetch_requested = false;
    g_adsb_fetch_running = true;
    g_adsb_fetch_complete = false;
    portEXIT_CRITICAL(&g_adsb_fetch_state_mux);

    const bool ok = fetchAircraftDataOnly(false);

    portENTER_CRITICAL(&g_adsb_fetch_state_mux);
    g_adsb_fetch_success = ok;
    g_adsb_fetch_running = false;
    g_adsb_fetch_complete = true;
    portEXIT_CRITICAL(&g_adsb_fetch_state_mux);
  }
}

bool requestAdsbFetchAsync() {
  if (g_adsb_fetch_task == nullptr) {
    return false;
  }

  bool can_request = false;
  portENTER_CRITICAL(&g_adsb_fetch_state_mux);
  if (!g_adsb_fetch_running && !g_adsb_fetch_requested) {
    g_adsb_fetch_requested = true;
    can_request = true;
  }
  portEXIT_CRITICAL(&g_adsb_fetch_state_mux);

  if (!can_request) {
    return false;
  }

  xTaskNotifyGive(g_adsb_fetch_task);
  return true;
}

void serviceAdsbFetchAsync() {
  bool complete = false;
  portENTER_CRITICAL(&g_adsb_fetch_state_mux);
  if (g_adsb_fetch_complete) {
    g_adsb_fetch_complete = false;
    complete = true;
  }
  portEXIT_CRITICAL(&g_adsb_fetch_state_mux);

  if (!complete) {
    return;
  }

  // Draw in the main loop only, after the background fetch has fully settled.
  ui::radarDisplayRefreshAircraft();
}
#endif

bool minuteClockWindowActive() {
  if (ui::radar::displayMode() != ui::radar::DisplayMode::kAuto) {
    return false;
  }
  const uint8_t minute_window_sec = ui::radar::clockMinuteWindowSec();
  if (!timeSync_isSynced()) {
    return false;
  }
  if (minute_window_sec == 0) {
    return false;
  }
  const time_t utc_time = timeSync_getUnixTime();
  const time_t local_time = tzCalc_getLocalTimeFromCache(utc_time);
  struct tm* tm_info = localtime(&local_time);
  return tm_info != nullptr && tm_info->tm_sec < minute_window_sec;
}

}  // namespace

void setup() {
  PR_SERIAL.begin(115200);
  delay(1000);  // Wait for USB CDC to enumerate
  PR_SERIAL.println();
  PR_SERIAL.println();
  PR_SERIAL.println("Plane Radar");
  PR_SERIAL.println("Plane Radar");
  PR_SERIAL.flush();
  
  services::reboot_log::recordBoot();
  
  delay(100);
  PR_SERIAL.printf("[SETUP] Heap: free=%u bytes, min=%u bytes\n",
                ESP.getFreeHeap(), ESP.getMinFreeHeap());
  PR_SERIAL.flush();

  services::reboot_log::setPhase("boot_button_init");
  bootButtonInit();
  services::reboot_log::setPhase("display_init");
  displayInit();
  tft.setBrightness(kBrightnessLevels[g_brightness_level_index]);
  services::reboot_log::setPhase("touch_init");
  hardware::touch::init();
  // Initialize settings sprite
  services::reboot_log::setPhase("settings_sprite_init");
  s_settings_sprite.setColorDepth(16);
  s_settings_sprite.createSprite(config::kDisplayWidth, config::kDisplayHeight);
  services::reboot_log::setPhase("web_fs_init");
  services::web::begin();
  PR_SERIAL.println("Initializing location and radar services");
  PR_SERIAL.flush();
  services::reboot_log::setPhase("data_fs_init");
  services::persistentStorageBegin();
  services::reboot_log::setPhase("flight_history_init");
  services::flight_history::init();
  services::reboot_log::setPhase("location_init");
  services::location::init();
  services::reboot_log::setPhase("weather_init");
  services::weather::init();
  services::reboot_log::setPhase("metar_init");
  services::metar::init();
  services::reboot_log::setPhase("radar_settings_init");
  ui::radar::rangeInit();
  services::reboot_log::setPhase("runway_cache_init");
  services::runway_cache::init();
  services::nearby_airports::init();
  services::reboot_log::setPhase("adsb_poll_init");
  services::adsb::setPollFn(kUseAsyncAdsbFetch ? adsbBackgroundPollWork : adsbPollWork);

#if defined(ESP32)
  if (kUseAsyncAdsbFetch) {
    services::reboot_log::setPhase("adsb_task_start");
    xTaskCreatePinnedToCore(
        adsbFetchTask,
        "adsbFetch",
        12288,
        nullptr,
        1,
        &g_adsb_fetch_task,
        0);
  }
#endif

  const bool setup_on_boot = wifiShowsSetupScreenOnBoot();
  PR_SERIAL.printf("Boot Wi-Fi setup pending: %s\n", setup_on_boot ? "yes" : "no");
  PR_SERIAL.flush();
  if (setup_on_boot) {
    services::reboot_log::setPhase("wifi_setup_screen");
    statusScreenPortal();
  }

  services::reboot_log::setPhase("wifi_connect");
  if (wifiSetupConnect()) {
    PR_SERIAL.println("Wi-Fi setup complete: connected");
    PR_SERIAL.flush();
    PR_SERIAL.printf("[NET] Connected SSID '%s' IP %s RSSI %d\n",
                  WiFi.SSID().c_str(), WiFi.localIP().toString().c_str(),
                  WiFi.RSSI());
    PR_SERIAL.flush();
    // Initialize NTP time sync after WiFi connects
    services::reboot_log::setPhase("ntp_init");
    timeSync_init();
    services::reboot_log::setPhase("weather_poll_now");
    services::weather::pollNow();
    services::reboot_log::setPhase("show_radar_connected");
    showRadarIfConnected();
    // Let heap/network settle briefly after portal close before first TLS fetch.
    g_last_adsb_fetch_ms = millis();
  } else {
    PR_SERIAL.println("Wi-Fi setup complete: not connected");
    PR_SERIAL.flush();
  }
  g_ota_next_check_ms = millis() + 30000UL;
  services::reboot_log::setPhase("loop_running");
}

void loop() {
  static unsigned long s_last_render_ms = 0;
  static unsigned long s_last_mode_sync_ms = 0;
  constexpr unsigned long kMaxFrameMs = 70;  // ~14 FPS max to prevent CPU starvation
  constexpr unsigned long kModeSyncIntervalMs = 10000;  // Verify mode every 10s

  services::reboot_log::updateHeartbeat();

  // The setup screen owns all display touches until Wi-Fi is connected.
  if (wifiPortalActive()) {
    wifiLoop();
    delay(kLoopYieldMs);
    return;
  }

  services::nearby_airports::tick();

  const uint32_t ota_now_ms = millis();
  if (WiFi.status() == WL_CONNECTED && g_ota_next_check_ms != 0 &&
      static_cast<int32_t>(ota_now_ms - g_ota_next_check_ms) >= 0) {
    g_ota_next_check_ms = ota_now_ms + (6UL * 60UL * 60UL * 1000UL);
    startOtaUpdateTask(false);
  }

  const bool update_prompt_context =
      !g_showing_ip_screen && !g_mode_menu_open && !g_settings_view_active &&
      !g_settings_editing_time &&
      ui::radarDisplayGetViewMode() == ui::radar::ViewMode::kRadar;
  if (update_prompt_context && handleOtaUpdatePrompt()) {
    timeSync_poll();
    wifiLoop();
    services::weather::poll();
    if (ui::metarDisplayShouldRender()) {
      services::metar::poll();
    }
    delay(20);
    return;
  }

  // Periodically sync the display to the saved mode to prevent drift,
  // but only when not in a temporary overlay view (Briefing, LocationPicker)
  const unsigned long now_ms = millis();
  if (ui::radarDisplayGetViewMode() == ui::radar::ViewMode::kRadar) {
    if (now_ms - s_last_mode_sync_ms > kModeSyncIntervalMs) {
      s_last_mode_sync_ms = now_ms;
      const auto current_mode = ui::radar::displayMode();
      if (current_mode == ui::radar::DisplayMode::kRadar) {
        ui::radar::setDisplayMode(ui::radar::DisplayMode::kRadar);
      } else if (current_mode == ui::radar::DisplayMode::kClock) {
        ui::radar::setDisplayMode(ui::radar::DisplayMode::kClock);
      } else if (current_mode == ui::radar::DisplayMode::kMetar) {
        ui::radar::setDisplayMode(ui::radar::DisplayMode::kMetar);
      } else if (current_mode == ui::radar::DisplayMode::kRadarMetar) {
        ui::radar::setDisplayMode(ui::radar::DisplayMode::kRadarMetar);
      } else {
        ui::radar::setDisplayMode(ui::radar::DisplayMode::kAuto);
      }
    }
  }

  handleBootButton();
  const bool touch_consumed = handleModeTouchUi();
  clearHoldHintIfNeeded();
  if (handleSwipeNavigation()) {
    s_last_render_ms = 0;
  }
  if (revertSwipeIfExpired()) {
    s_last_render_ms = 0;
  }
  hardware::touch::Point tap = {};
  if (!touch_consumed && hardware::touch::readTap(&tap) && !g_showing_ip_screen) {
    // If in settings view, delegate all taps to settings handler
    if (ui::radarDisplayGetViewMode() == ui::radar::ViewMode::kSettings) {
      ui::radar::SettingsMenuItem item = ui::radarDisplayHandleSettingsTouch(tap.x, tap.y);
      // TODO: Handle settings menu item selection (open pickers, toggle modes, etc.)
      // For now, just redraw - taps are detected and menu items can be identified
      s_last_render_ms = 0;
    } else {
      // Radar view - let the radar display decide whether the tap hits an aircraft.
      const ui::MetarTouchAction metar_action =
          ui::metarDisplayHandleTouch(tap.x, tap.y);
      if (metar_action != ui::MetarTouchAction::kIgnored) {
        s_last_render_ms = 0;
        if (metar_action == ui::MetarTouchAction::kOpenModeMenu) {
          triggerModeMenuFromHold();
        } else {
          if (metar_action == ui::MetarTouchAction::kShowRadar) {
            g_last_adsb_fetch_ms = 0;
          }
          ui::radarDisplayDraw();
        }
      } else {
        const bool was_detail =
            ui::radarDisplayGetViewMode() == ui::radar::ViewMode::kDetail;
        ui::radarDisplayHandleTouch(tap.x, tap.y);
        s_last_render_ms = 0;  // Force immediate render on touch
        if (was_detail &&
            ui::radarDisplayGetViewMode() == ui::radar::ViewMode::kRadar) {
          ui::radarDisplayDraw();
          return;
        }
      }
    }
  }
  ui::radarDisplayTick();

  timeSync_poll();
  wifiLoop();

  // While a portal is active, keep the loop lightweight so WiFiManager
  // request handling is not starved by display/radar work.
  if (wifiPortalActive()) {
    delay(kLoopYieldMs);
    return;
  }

  services::weather::poll();
  if (ui::metarDisplayShouldRender()) {
    services::metar::poll();
  }

  // Handle IP address screen display and timeout
  if (g_showing_ip_screen) {
    if (!statusScreenIPAddressTick()) {
      g_showing_ip_screen = false;
      if (g_radar_visible) {
        ui::radarDisplayDraw();
      }
    }
    delay(kLoopYieldMs);
    return;
  }

  // Keep the mode menu persistent: while open, suppress regular radar redraws
  // and data-driven refreshes so the picker stays visible and interactive.
  if (g_mode_menu_open) {
    if (g_mode_menu_opened_ms != 0 &&
        millis() - g_mode_menu_opened_ms >= kModeMenuTimeoutMs) {
      closeModeMenuWithoutChange();
    }
    if (!g_mode_menu_open) {
      delay(kLoopYieldMs);
      return;
    }
    delay(kLoopYieldMs);
    return;
  }

  // Handle settings view - only redraw when tap circle updates or state changes
  if (g_settings_view_active) {
    if (g_settings_editing_time) {
      // Draw time picker dial
      if (g_settings_needs_redraw) {
        drawTimePickerDial();
        g_settings_needs_redraw = false;
      }
    } else {
      // Draw settings screen with rows
      static unsigned long last_circle_state_ms = 0;
      unsigned long now_ms = millis();
      bool circle_visible = (g_settings_last_tap_x >= 0 && g_settings_last_tap_y >= 0 && (now_ms - g_settings_last_tap_time_ms) < 300);
      bool circle_changed = (circle_visible != (last_circle_state_ms > 0));
      
      if (g_settings_needs_redraw || circle_changed) {
        drawSettingsScreen();
        g_settings_needs_redraw = false;
        last_circle_state_ms = circle_visible ? now_ms : 0;
      }
    }
    delay(20);  // Low refresh rate when not updating
    return;
  }

  if (ui::metarDisplayTick()) {
    ui::radarDisplayDraw();
    s_last_render_ms = millis();
  }

  static bool display_center_initialized = false;
  static double last_display_center_lat = 0.0;
  static double last_display_center_lon = 0.0;
  double display_center_lat = 0.0;
  double display_center_lon = 0.0;
  services::location::displayPosition(&display_center_lat, &display_center_lon);
  if (!display_center_initialized ||
      display_center_lat != last_display_center_lat ||
      display_center_lon != last_display_center_lon) {
    g_last_adsb_fetch_ms = 0;
    last_display_center_lat = display_center_lat;
    last_display_center_lon = display_center_lon;
    display_center_initialized = true;
  }

  const bool wifi_connected_now = (WiFi.status() == WL_CONNECTED);
  if (wifi_connected_now != g_prev_wifi_connected) {
    if (wifi_connected_now) {
      PR_SERIAL.printf("[WiFi] Link up: SSID '%s' IP %s RSSI %d\n",
                    WiFi.SSID().c_str(), WiFi.localIP().toString().c_str(),
                    WiFi.RSSI());
    } else {
      PR_SERIAL.println("[WiFi] Link down");
    }
    g_prev_wifi_connected = wifi_connected_now;
  }

  // Periodically log heap to diagnose memory pressure during runtime.
  static unsigned long last_heap_log_ms = 0;
  if (millis() - last_heap_log_ms >= 15000) {
    last_heap_log_ms = millis();
    const String ip_str = wifi_connected_now
                              ? WiFi.localIP().toString()
                              : String("0.0.0.0");
    PR_SERIAL.printf("[LOOP] IP=%s Aircraft=%u Heap: free=%u, min=%u\n",
                  ip_str.c_str(),
                  static_cast<unsigned>(services::adsb::aircraftCount()),
                  ESP.getFreeHeap(), ESP.getMinFreeHeap());
  }

  if (!wifi_connected_now) {
    if (g_radar_visible) {
      if (!wifiPortalActive()) {
        PR_SERIAL.println("WiFi lost — will reconnect");
      }
      g_radar_visible = false;
    }

    if (wifiPortalActive()) {
      g_wifi_down_since = 0;
      delay(kLoopYieldMs);
      return;
    }

    if (g_wifi_down_since == 0) {
      g_wifi_down_since = millis();
    }

    const unsigned long down_ms = millis() - g_wifi_down_since;
    if (down_ms >= config::kWifiDownGraceMs &&
        millis() - g_last_reconnect_ms >= config::kWifiReconnectIntervalMs) {
      g_last_reconnect_ms = millis();
      if (wifiReconnect()) {
        g_wifi_down_since = 0;
        // Re-trigger NTP sync when Wi-Fi reconnects after startup.
        timeSync_resync();
        services::weather::pollNow();
        showRadarIfConnected();
      }
    }
  } else {
    g_wifi_down_since = 0;
    if (!g_radar_visible) {
      showRadarIfConnected();
      // reset clock timer
      g_last_clock_ms = millis();
      if (services::adsb::pollingAllowed(ui::radar::clockOnlyModeEnabled(),
                                        isNightModeActive()) &&
          millis() - s_last_render_ms >= kMaxFrameMs) {
        s_last_render_ms = millis();
        g_last_adsb_fetch_ms = millis() - config::kAdsbFetchIntervalMs;
#if defined(ESP32)
        if (kUseAsyncAdsbFetch) {
          requestAdsbFetchAsync();
        } else
#endif
        fetchAndDrawAircraft();
        g_last_adsb_fetch_ms = millis();
      }
    } else {
      if (ui::radar::radarOnlyModeEnabled() && !isNightModeActive()) {
        if (millis() - g_last_clock_ms >= config::kAdsbFetchIntervalMs) {
          if (millis() - s_last_render_ms >= kMaxFrameMs) {
            g_last_clock_ms = millis();
            s_last_render_ms = millis();
            ui::radarDisplayRefreshAircraft();
          }
        }
      }

      const bool clock_window_active = minuteClockWindowActive();
      const bool clock_display_active = ui::radarDisplayIsClockVisible();
      const unsigned long fetch_interval_ms = services::adsb::speedAdaptiveFetchIntervalMs(
          services::adsb::trafficSpeedSummary());

      // The Auto clock window affects rendering, not ADS-B polling.
      if (services::adsb::pollingAllowed(ui::radar::clockOnlyModeEnabled(),
                                        isNightModeActive()) &&
          millis() - g_last_adsb_fetch_ms >= fetch_interval_ms) {
#if defined(ESP32)
        if (kUseAsyncAdsbFetch) {
          if (requestAdsbFetchAsync()) {
            g_last_adsb_fetch_ms = millis();
          }
        } else
#endif
        if (millis() - s_last_render_ms >= kMaxFrameMs) {
          g_last_adsb_fetch_ms = millis();
          s_last_render_ms = millis();
          fetchAndDrawAircraft();
        }
      }

#if defined(ESP32)
      if (kUseAsyncAdsbFetch) {
        serviceAdsbFetchAsync();
      }
#endif

      // Refresh clock view at frame cadence so second-hand sweep is smooth,
      // independent of ADS-B polling cadence.
      if (clock_window_active || clock_display_active) {
        constexpr unsigned long kClockFrameIntervalMs = 70;
        if (millis() - g_last_clock_ms >= kClockFrameIntervalMs) {
          if (millis() - s_last_render_ms >= kMaxFrameMs) {
            g_last_clock_ms = millis();
            s_last_render_ms = millis();
            ui::radarDisplayRefreshAircraft();
          }
        }
      }

      // Fast redraw for emergency blink - must be faster than the 80ms OFF window
      static unsigned long s_last_emergency_blink_ms = 0;
      if (ui::radarDisplayHasEmergency()) {
        constexpr unsigned long kEmergencyBlinkFrameMs = 60;
        if (millis() - s_last_emergency_blink_ms >= kEmergencyBlinkFrameMs) {
          if (millis() - s_last_render_ms >= kMaxFrameMs) {
            s_last_emergency_blink_ms = millis();
            s_last_render_ms = millis();
            ui::radarDisplayRefreshAircraft();
          }
        }
      }

      // Keep the radar sweep hand aligned to real-time second changes.
      // The display module itself guards by current view/mode, so call this
      // every loop to avoid missing updates due to stale mode state.
      ui::radarDisplayTickSecondMarker();
    }
  }

  // Keep the age warning current even when Wi-Fi is down and no fetch completes.
  static unsigned long s_last_stale_redraw_ms = 0;
  if (millis() - s_last_stale_redraw_ms >= 5000UL) {
    s_last_stale_redraw_ms = millis();
    const services::adsb::Stats stats = services::adsb::getStats();
    if (services::adsb::isSnapshotStale(stats) &&
        millis() - s_last_render_ms >= kMaxFrameMs) {
      s_last_render_ms = millis();
      ui::radarDisplayRefreshAircraft();
    }
  }

  delay(kLoopYieldMs);
}
