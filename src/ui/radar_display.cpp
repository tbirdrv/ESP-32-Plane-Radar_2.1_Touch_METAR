#include "ui/radar_display.h"

#include <lgfx/v1/lgfx_fonts.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <cstdlib>
#include <time.h>

#include "config.h"
#include "hardware/display.h"
#include "hardware/lgfx_config.hpp"
#include "hardware/display_font.h"
#include "services/adsb_client.h"
#include "services/radar_location.h"
#include "services/runway_cache.h"
#include "services/time_sync.h"
#include "services/timezone_calc.h"
#include "services/weather.h"
#include "ui/aircraft_tag_layout.h"
#include "ui/flip_clock_color.h"
#include "ui/flip_clock_digits.h"
#include "ui/radar_range.h"
#include "ui/radar_theme.h"
#include "ui/metar_display.h"
#include "ui/runway_overlay.h"

// Uncomment to test emergency aircraft visualization with a simulated emergency code
// Replace "AA0000" with any real aircraft hex code from your radar to test
// #define TEST_EMERGENCY_HEX "AA0000"

extern "C" {
extern const uint8_t _binary_data_flip_clock_digits_bin_start[];
extern const uint8_t _binary_data_flip_clock_digits_bin_end[];
}

namespace ui {

void radarDisplayRefreshAircraft();

// Clock display mode: true when showing clock, false when showing radar
static bool s_show_clock_mode = false;

enum class ClockWeatherPage : uint8_t {
  kNow,
  kForecast,
};

static ClockWeatherPage s_clock_weather_page = ClockWeatherPage::kNow;
static bool s_flip_slot_active = false;
static uint32_t s_flip_slot_started_ms = 0;

namespace radar {

uint16_t kColorBackground = 0x0000;
uint16_t kColorGrid = 0x0320;
uint16_t kColorLabel = 0xFFFF;
uint16_t kColorCenter = 0xFFFF;
uint16_t kColorAircraft = 0x001F;
uint16_t kColorTrackVector = 0xFFFF;
uint16_t kColorTagType = 0x5DFF;
uint16_t kColorTagAltitude = 0xFFE0;
uint16_t kColorRunway = 0x4D5F;
uint16_t kColorRunwayLabel = 0x7DFF;

}  // namespace radar

namespace {

uint8_t lerpByte(uint8_t a, uint8_t b, float t) {
  return static_cast<uint8_t>(lroundf(a + (b - a) * t));
}

// Helper: parse HH:MM time string into hour and minute
bool parseTimeString(const char* time_str, int& hour, int& minute) {
  if (!time_str || time_str[0] == '\0') {
    return false;
  }
  if (sscanf(time_str, "%d:%d", &hour, &minute) != 2) {
    return false;
  }
  return (hour >= 0 && hour < 24 && minute >= 0 && minute < 60);
}

void formatHhMmLabel(const char* hhmm, bool use_24h, char* out, size_t out_len) {
  if (out == nullptr || out_len == 0) {
    return;
  }
  out[0] = '\0';
  int hour = 0;
  int minute = 0;
  if (!parseTimeString(hhmm, hour, minute)) {
    return;
  }
  if (use_24h) {
    snprintf(out, out_len, "%02d:%02d", hour, minute);
  } else {
    const int hour12 = hour % 12 == 0 ? 12 : hour % 12;
    snprintf(out, out_len, "%d:%02d %s", hour12, minute, hour >= 12 ? "PM" : "AM");
  }
}

// Helper: check if current local time is within night mode range
bool isNightModeActive(time_t local_time, const char* start_time_str, const char* end_time_str) {
  int start_hour, start_min, end_hour, end_min;
  if (!parseTimeString(start_time_str, start_hour, start_min) ||
      !parseTimeString(end_time_str, end_hour, end_min)) {
    return false;
  }

  struct tm* tm_info = localtime(&local_time);
  if (!tm_info) {
    return false;
  }
  
  const int current_hour = tm_info->tm_hour;
  const int current_min = tm_info->tm_min;
  const int current_total_min = current_hour * 60 + current_min;
  const int start_total_min = start_hour * 60 + start_min;
  const int end_total_min = end_hour * 60 + end_min;
  
  // Handle wrap-around (e.g., 22:00 to 06:00 crossing midnight)
  if (start_total_min < end_total_min) {
    // Normal range (e.g., 08:00 to 17:00)
    return current_total_min >= start_total_min && current_total_min < end_total_min;
  } else {
    // Wrap-around range (e.g., 22:00 to 06:00)
    return current_total_min >= start_total_min || current_total_min < end_total_min;
  }
}

uint16_t displayRgbColor(uint8_t r, uint8_t g, uint8_t b) {
  // GC9A01 on this board has BGR panel order; swap R/B to match.
  return config::kDisplayRgbOrder ? tft.color565(b, g, r) : tft.color565(r, g, b);
}

uint16_t rgb565Lerp(uint8_t r1, uint8_t g1, uint8_t b1,
                    uint8_t r2, uint8_t g2, uint8_t b2, float t) {
  return displayRgbColor(lerpByte(r1, r2, t), lerpByte(g1, g2, t),
                         lerpByte(b1, b2, t));
}

uint16_t groundSpeedColor(float speed_knots) {
  if (speed_knots <= 150.0f) {
    return rgb565Lerp(0, 64, 255, 0, 220, 255, speed_knots / 150.0f);
  }
  if (speed_knots <= 300.0f) {
    return rgb565Lerp(0, 220, 255, 50, 235, 80, (speed_knots - 150.0f) / 150.0f);
  }
  if (speed_knots <= 450.0f) {
    return rgb565Lerp(50, 235, 80, 255, 220, 0, (speed_knots - 300.0f) / 150.0f);
  }
  return rgb565Lerp(255, 220, 0, 255, 55, 55,
                    std::min(1.0f, (speed_knots - 450.0f) / 150.0f));
}

uint16_t altitudeColor(int32_t alt_ft) {
  if (alt_ft < 0) {
    return tft.color565(160, 160, 160);
  }

  int32_t agl_ft = alt_ft - services::location::displayElevationFt();
  if (agl_ft < 0) {
    agl_ft = 0;
  }
  if (agl_ft > config::kAltGradMaxAglFt) {
    agl_ft = config::kAltGradMaxAglFt;
  }

  if (agl_ft <= config::kAltGradWarmStartAglFt) {
    const float t = static_cast<float>(agl_ft) /
                    static_cast<float>(config::kAltGradWarmStartAglFt);
    return rgb565Lerp(0, 64, 255, 0, 255, 255, t);
  }
  if (agl_ft <= config::kAltGradGreenTopAglFt) {
    const float t = static_cast<float>(agl_ft - config::kAltGradWarmStartAglFt) /
                    static_cast<float>(config::kAltGradGreenTopAglFt - config::kAltGradWarmStartAglFt);
    return rgb565Lerp(0, 255, 255, 0, 255, 0, t);
  }
  if (agl_ft <= config::kAltGradYellowTopAglFt) {
    const float t = static_cast<float>(agl_ft - config::kAltGradGreenTopAglFt) /
                    static_cast<float>(config::kAltGradYellowTopAglFt - config::kAltGradGreenTopAglFt);
    return rgb565Lerp(0, 255, 0, 255, 255, 0, t);
  }

  const float t = static_cast<float>(agl_ft - config::kAltGradYellowTopAglFt) /
                  static_cast<float>(config::kAltGradMaxAglFt - config::kAltGradYellowTopAglFt);
  return rgb565Lerp(255, 255, 0, 255, 64, 0, t);
}

// Emergency squawk codes: 7500=hijacking, 7600=radio failure, 7700=general emergency
bool isEmergencySquawk(const char* squawk) {
  if (!squawk || squawk[0] == '\0') return false;
  const char* emergency_codes[] = {"7500", "7600", "7700"};
  for (const char* code : emergency_codes) {
    if (strcmp(squawk, code) == 0) return true;
  }
  return false;
}

// Emergency test hex code (set via web portal) - empty string if not testing, stored in lowercase
static char s_emergency_test_hex[8] = "";

// For testing emergency visualization with dynamic hex code from web portal
bool isTestEmergency(const char* hex) {
  if (!hex || !s_emergency_test_hex[0]) {
    return false;
  }
  // Case-insensitive comparison by converting input to uppercase for comparison
  char hex_upper[8] = "";
  strncpy(hex_upper, hex, sizeof(hex_upper) - 1);
  for (size_t i = 0; hex_upper[i] != '\0' && i < sizeof(hex_upper) - 1; ++i) {
    if (hex_upper[i] >= 'a' && hex_upper[i] <= 'f') {
      hex_upper[i] = static_cast<char>(hex_upper[i] - 'a' + 'A');
    }
  }
  // Compare uppercase version of input with uppercase stored hex
  return strcmp(hex_upper, s_emergency_test_hex) == 0;
}

bool shouldBlinkEmergencyTag() {
  // Fast blink: 300ms cycle, 220ms ON / 80ms OFF (~73% on-time)
  return (millis() % 300) < 220;
}

// Shared buzzer output arbitration: emergency pulse OR active alarm.
bool s_emergency_buzzer_requested = false;
bool s_alarm_buzzer_requested = false;
bool s_buzzer_output_state = false;

void applyBuzzerOutput() {
  const bool desired = s_emergency_buzzer_requested || s_alarm_buzzer_requested;
  if (desired != s_buzzer_output_state) {
    s_buzzer_output_state = desired;
    waveshare_s3touch::tcaSet(config::kTca9554BuzzerPin, s_buzzer_output_state);
  }
}

void updateEmergencyBuzzer(bool has_emergency) {
  // Emergency pulse remains controlled by the emergency buzzer setting.
  s_emergency_buzzer_requested =
      has_emergency && shouldBlinkEmergencyTag() && ui::radar::buzzerEnabled();
  applyBuzzerOutput();
}

// Update alarm trigger and buzzer state based on current time and alarm settings
void updateAlarmBuzzer() {
  static unsigned long s_last_alarm_check_ms = 0;
  static int s_last_alarm_minute = -1;

  auto refreshAlarmBuzzerOutput = []() {
    // Alarm chime is independent from emergency buzzer setting.
    s_alarm_buzzer_requested =
      ui::radar::isAlarmActive() && !ui::radar::isAlarmMuted();
    applyBuzzerOutput();
  };
  
  // Check alarm trigger every minute (avoid redundant checks)
  const unsigned long now_ms = millis();
  if (now_ms - s_last_alarm_check_ms < 1000) {
    refreshAlarmBuzzerOutput();
    return;
  }
  s_last_alarm_check_ms = now_ms;
  
  // Get current local time
  if (!ui::radar::alarmEnabled()) {
    s_last_alarm_minute = -1;
    refreshAlarmBuzzerOutput();
    return;  // Alarm disabled, skip checking
  }
  
  if (!timeSync_isSynced()) {
    refreshAlarmBuzzerOutput();
    return;  // Time not synced yet
  }
  
  time_t local_sec = tzCalc_getLocalTimeFromCache(timeSync_getUnixTime());
  struct tm* tm_info = localtime(&local_sec);
  if (!tm_info) {
    refreshAlarmBuzzerOutput();
    return;
  }
  int current_hour = tm_info->tm_hour;
  int current_minute = tm_info->tm_min;
  
  // Parse alarm time (HH:MM format)
  const char* alarm_str = ui::radar::alarmTime();
  int alarm_hour = 0, alarm_minute = 0;
  if (!parseTimeString(alarm_str, alarm_hour, alarm_minute)) {
    refreshAlarmBuzzerOutput();
    return;
  }
  
  // Trigger alarm when current time matches alarm time (within the same minute)
  if (current_hour == alarm_hour && current_minute == alarm_minute) {
    if (s_last_alarm_minute != current_minute) {
      // First time we see this minute - trigger alarm
      ui::radar::activateAlarm();
      s_last_alarm_minute = current_minute;
      PR_SERIAL.printf("Alarm triggered at %02d:%02d\n", current_hour, current_minute);
    }
  } else {
    // Not the alarm minute - reset so we can trigger again next occurrence
    s_last_alarm_minute = -1;
  }

  refreshAlarmBuzzerOutput();
}

static bool s_has_emergency = false;  // true when any emergency aircraft visible
bool radarDisplayHasEmergency() { return s_has_emergency; }

bool s_label_metrics_ready = false;
bool s_cardinal_use_vlw = false;
bool s_scale_use_vlw = false;
bool s_clock_use_vlw = false;
float s_cardinal_vlw_size = 0.56f;
float s_scale_vlw_size = 0.50f;
float s_clock_vlw_size = 1.12f;
float s_tag_vlw_size = 0.56f;
float s_tag_scale = 1.0f;  // Scale multiplier for tag font (1.25 for emergency)
const lgfx::GFXfont* s_cardinal_gfx = &fonts::FreeSansBold12pt7b;
const lgfx::GFXfont* s_scale_gfx = &fonts::FreeSansBold9pt7b;
const lgfx::GFXfont* s_clock_gfx = &fonts::FreeSansBold18pt7b;
const lgfx::GFXfont* s_tag_gfx = &fonts::FreeSansBold12pt7b;

bool s_tag_label_metrics_ready = false;
bool s_tag_use_vlw = false;

int s_clock_ac_last_x = radar::kCenterX;
int s_clock_ac_last_y = radar::kCenterY;
bool s_clock_ac_has_last_pos = false;

int s_scale_label_max_w = 0;
int s_scale_label_h = 0;

lgfx::LovyanGFX* s_draw = &tft;
LGFX_Sprite s_frame(&tft);
bool s_frame_ready = false;
LGFX_Sprite s_radar_bg(&tft);
bool s_radar_bg_ready = false;
bool s_radar_bg_dirty = true;
LGFX_Sprite s_clock_bg(&tft);
bool s_clock_bg_ready = false;
bool s_clock_bg_dirty = true;

// Persistent sprite diagnostics for boot logging
struct SpriteDiag {
  const char* name;
  uint32_t buffer_addr;
  bool allocated;
  const char* location;  // "PSRAM" or "HEAP"
  uint32_t timestamp_ms;
} s_sprite_diags[3] = {
  {"frame", 0, false, "NONE", 0},
  {"radar_bg", 0, false, "NONE", 0},
  {"clock_bg", 0, false, "NONE", 0}
};

int s_prev_second_x = 0;
int s_prev_second_y = 0;
bool s_prev_second_valid = false;
unsigned long s_last_sweep_step_ms = 0;
time_t s_last_sweep_local_sec = static_cast<time_t>(-1);

unsigned long s_range_flash_until_ms = 0;
constexpr unsigned long kRangeFlashMs = 220;

unsigned long s_location_overlay_until_ms = 0;
constexpr unsigned long kLocationOverlayMs = 10000;
char s_location_overlay_name[24] = "";

// Keep radar visible briefly after transient no-aircraft polls to avoid
// clock/radar mode flapping that looks like display blinking.
unsigned long s_last_nonzero_aircraft_ms = 0;
constexpr unsigned long kAircraftPresenceHoldMs = 15000;

// View mode: radar or aircraft detail screen
ui::radar::ViewMode s_view_mode = ui::radar::ViewMode::kRadar;
services::adsb::Aircraft s_selected_aircraft{};
unsigned long s_detail_opened_ms = 0;
constexpr unsigned long kDetailAutoCloseMs = 10000;

services::adsb::Aircraft s_aircraft_snapshot[services::adsb::kMaxAircraft];
size_t s_aircraft_snapshot_count = 0;

const services::adsb::Aircraft* refreshAircraftSnapshot(size_t* count_out = nullptr) {
  services::adsb::copyAircraftSnapshot(s_aircraft_snapshot,
                                       services::adsb::kMaxAircraft,
                                       &s_aircraft_snapshot_count);
  if (count_out != nullptr) {
    *count_out = s_aircraft_snapshot_count;
  }
  return s_aircraft_snapshot;
}

void drawAlarmTouchOverlay() {
  if (!ui::radar::isAlarmActive()) {
    return;
  }

  constexpr int kTopInsetPx = 34;
  constexpr int kBottomInsetPx = 34;
  const uint16_t top_color = tft.color565(255, 220, 120);
  const uint16_t bottom_color = tft.color565(255, 120, 120);

  displayFontSetBitmap(*s_draw, &fonts::FreeSansBold24pt7b);
  s_draw->setTextDatum(textdatum_t::middle_center);
  s_draw->setTextSize(1);

  const int label_h = s_draw->fontHeight();
  const int kLabelTopY = kTopInsetPx + (label_h / 2);
  const int kLabelBottomY = radar::kSize - kBottomInsetPx - (label_h / 2);

  if (!ui::radar::isAlarmMuted()) {
    s_draw->setTextColor(top_color, radar::kColorBackground);
    s_draw->drawString("MUTE", radar::kCenterX, kLabelTopY);
  }

  s_draw->setTextColor(bottom_color, radar::kColorBackground);
  s_draw->drawString("STOP", radar::kCenterX, kLabelBottomY);

  displayFontSetBitmap(*s_draw, &fonts::FreeSansBold12pt7b);
  s_draw->setTextSize(1);
  s_draw->setTextDatum(textdatum_t::top_left);
}

class DrawScope {
 public:
  explicit DrawScope(lgfx::LovyanGFX& gfx) : prev_(s_draw) { s_draw = &gfx; }
  ~DrawScope() { s_draw = prev_; }

 private:
  lgfx::LovyanGFX* prev_;
};

int absDiff(int a, int b) { return std::abs(a - b); }

int measureGfxHeight(const lgfx::GFXfont& font) {
  tft.setFont(&font);
  tft.setTextSize(1);
  return tft.fontHeight();
}

int measureVlwHeight(float size) {
  tft.setTextSize(size);
  return tft.fontHeight();
}

float findVlwSizeForHeight(int target_px) {
  float lo = 0.25f;
  float hi = 1.2f;
  for (int i = 0; i < 16; ++i) {
    const float mid = (lo + hi) * 0.5f;
    if (measureVlwHeight(mid) < target_px) {
      lo = mid;
    } else {
      hi = mid;
    }
  }
  return hi;
}

void applyScaleStyle();

const lgfx::GFXfont* pickGfxFontClosest(
    int target_px, const lgfx::GFXfont* const* candidates, size_t count) {
  const lgfx::GFXfont* best = candidates[0];
  int best_diff = absDiff(measureGfxHeight(*best), target_px);

  for (size_t i = 1; i < count; ++i) {
    const int diff = absDiff(measureGfxHeight(*candidates[i]), target_px);
    if (diff < best_diff) {
      best_diff = diff;
      best = candidates[i];
    }
  }
  return best;
}

void initLabelMetrics() {
  if (s_label_metrics_ready) {
    return;
  }

  const int cardinal_target = radar::kCardinalLabelHeightPx;

  if (displayFontIsSmooth()) {
    s_cardinal_use_vlw = true;
    s_cardinal_vlw_size = findVlwSizeForHeight(cardinal_target);
    const int cardinal_h = measureVlwHeight(s_cardinal_vlw_size);
    const int scale_target = cardinal_h - radar::kScaleBelowCardinalPx;
    s_scale_use_vlw = true;
    s_scale_vlw_size = findVlwSizeForHeight(scale_target);

    const int clock_target = cardinal_target * 3;
    s_clock_use_vlw = true;
    s_clock_vlw_size =
      std::max(findVlwSizeForHeight(clock_target), 1.35f);
  } else {
    const lgfx::GFXfont* cardinal_candidates[] = {&fonts::FreeSansBold12pt7b,
                                                  &fonts::FreeSansBold9pt7b};
    s_cardinal_gfx =
        pickGfxFontClosest(cardinal_target, cardinal_candidates, 2);
    s_cardinal_use_vlw = false;

    const int cardinal_h = measureGfxHeight(*s_cardinal_gfx);
    const int scale_target = cardinal_h - radar::kScaleBelowCardinalPx;
    const lgfx::GFXfont* scale_candidates[] = {&fonts::FreeSansBold9pt7b,
                                               &fonts::FreeSansBold12pt7b};
    s_scale_gfx = pickGfxFontClosest(scale_target, scale_candidates, 2);
    s_scale_use_vlw = false;

    const int clock_target = cardinal_target * 3;
    const lgfx::GFXfont* clock_candidates[] = {&fonts::FreeSansBold24pt7b,
                                               &fonts::FreeSansBold18pt7b,
                                               &fonts::FreeSansBold12pt7b};
    s_clock_gfx = pickGfxFontClosest(clock_target, clock_candidates, 3);
    s_clock_use_vlw = false;
  }

  applyScaleStyle();
  s_scale_label_h = tft.fontHeight();
  s_scale_label_max_w = 0;
  char label[12];
  for (size_t i = 0; i < radar::kRangePresetCount; ++i) {
    for (bool miles : {false, true}) {
      radar::formatRing3Label(label, sizeof(label), radar::kRangePresets[i].ring3_km,
                              miles);
      const int w = tft.textWidth(label);
      if (w > s_scale_label_max_w) {
        s_scale_label_max_w = w;
      }
    }
  }

  s_label_metrics_ready = true;
}

void initTagLabelMetrics() {
  if (s_tag_label_metrics_ready) {
    return;
  }

  const int target = radar::kAircraftTagLabelHeightPx;
  if (displayFontIsSmooth()) {
    s_tag_use_vlw = true;
    s_tag_vlw_size = findVlwSizeForHeight(target);
  } else {
    const lgfx::GFXfont* tag_candidates[] = {&fonts::FreeSansBold12pt7b,
                                               &fonts::FreeSansBold9pt7b};
    s_tag_gfx = pickGfxFontClosest(target, tag_candidates, 2);
    s_tag_use_vlw = false;
  }

  s_tag_label_metrics_ready = true;
}

void initPalette() {
  radar::kColorBackground = tft.color565(radar::kBgR, radar::kBgG, radar::kBgB);
  radar::kColorGrid = tft.color565(radar::kGridR, radar::kGridG, radar::kGridB);
  radar::kColorLabel = tft.color565(255, 255, 255);
  radar::kColorCenter = tft.color565(255, 255, 255);
  // GC9A01 BGR panel: swap R/B in color565 so logical red renders red on screen.
  if (config::kDisplayRgbOrder) {
    radar::kColorAircraft =
        tft.color565(radar::kAircraftB, radar::kAircraftG, radar::kAircraftR);
  } else {
    radar::kColorAircraft =
        tft.color565(radar::kAircraftR, radar::kAircraftG, radar::kAircraftB);
  }
  radar::kColorTrackVector =
      tft.color565(radar::kTrackR, radar::kTrackG, radar::kTrackB);
  radar::kColorTagType =
      tft.color565(radar::kTagTypeR, radar::kTagTypeG, radar::kTagTypeB);
  radar::kColorTagAltitude =
      tft.color565(radar::kTagAltR, radar::kTagAltG, radar::kTagAltB);
  radar::kColorRunway =
      tft.color565(radar::kRunwayR, radar::kRunwayG, radar::kRunwayB);
  radar::kColorRunwayLabel = tft.color565(radar::kRunwayLabelR, radar::kRunwayLabelG,
                                          radar::kRunwayLabelB);
}

constexpr float kKmPerDeg = 111.0f;

void offsetKmFromCenter(float lat, float lon, float* dx_km, float* dy_km,
                        float* dist_km) {
  double center_lat = 0.0;
  double center_lon = 0.0;
  services::location::displayPosition(&center_lat, &center_lon);
  *dx_km =
      static_cast<float>(lon - center_lon) * kKmPerDeg;
  *dy_km =
      static_cast<float>(lat - center_lat) * kKmPerDeg;
  *dist_km = sqrtf((*dx_km) * (*dx_km) + (*dy_km) * (*dy_km));
}

float innerRingMaxKm() {
  const float outer_km = radar::rangeCurrent().outer_km;
  return outer_km * (static_cast<float>(radar::kGridOuterRadius -
                                       radar::kAircraftInsideRingInsetPx) /
                     static_cast<float>(radar::kGridOuterRadius));
}

/** Flat lat/lon as x/y: 1° ≈ 111 km, north = screen up. */
void latLonToScreen(float lat, float lon, int* out_x, int* out_y) {
  const float outer_km = radar::rangeCurrent().outer_km;
  const float px_per_km = static_cast<float>(radar::kGridOuterRadius) / outer_km;

  float dx_km = 0.0f;
  float dy_km = 0.0f;
  float dist_km = 0.0f;
  offsetKmFromCenter(lat, lon, &dx_km, &dy_km, &dist_km);

  *out_x = radar::kCenterX + static_cast<int>(lroundf(dx_km * px_per_km));
  *out_y = radar::kCenterY - static_cast<int>(lroundf(dy_km * px_per_km));
}

bool isInsideOuterRingKm(float dist_km) { return dist_km <= innerRingMaxKm(); }

int distSqFromCenter(int x, int y) {
  const int dx = x - radar::kCenterX;
  const int dy = y - radar::kCenterY;
  return dx * dx + dy * dy;
}

bool isInsideOuterRing(int x, int y) {
  const int max_r = radar::kGridOuterRadius - radar::kAircraftInsideRingInsetPx;
  return distSqFromCenter(x, y) <= max_r * max_r;
}

/** Rim dot from true bearing; always on screen edge (even if target is 50+ km away). */
bool beyondRingEdgeDotFromLatLon(float lat, float lon, int* out_x, int* out_y) {
  float dx_km = 0.0f;
  float dy_km = 0.0f;
  float dist_km = 0.0f;
  offsetKmFromCenter(lat, lon, &dx_km, &dy_km, &dist_km);
  if (dist_km < 0.01f) {
    return false;
  }
  if (isInsideOuterRingKm(dist_km)) {
    return false;
  }

  const int cx = radar::kCenterX;
  const int cy = radar::kCenterY;
  const int rim_r = radar::kCenterX - radar::kBeyondRingScreenMarginPx;
  const float angle_rad = atan2f(dx_km, dy_km);

  *out_x = cx + static_cast<int>(lroundf(sinf(angle_rad) * rim_r));
  *out_y = cy - static_cast<int>(lroundf(cosf(angle_rad) * rim_r));
  return true;
}

void drawBeyondRingDot(int x, int y, uint16_t color) {
  s_draw->fillCircle(x, y, radar::kBeyondRingDotRadiusPx, color);
}

void clipPointToOuterRing(int x0, int y0, int* x1, int* y1) {
  const int max_r = radar::kGridOuterRadius;
  const int max_r_sq = max_r * max_r;
  if (distSqFromCenter(*x1, *y1) <= max_r_sq) {
    return;
  }

  const int dx = *x1 - x0;
  const int dy = *y1 - y0;
  float t = 1.0f;
  for (int step = 0; step < 20; ++step) {
    const int px = x0 + static_cast<int>(lroundf(dx * t));
    const int py = y0 + static_cast<int>(lroundf(dy * t));
    if (distSqFromCenter(px, py) <= max_r_sq) {
      *x1 = px;
      *y1 = py;
      return;
    }
    t -= 0.05f;
    if (t <= 0.0f) {
      *x1 = x0;
      *y1 = y0;
      return;
    }
  }
}

int speedLineLengthPx(float gs_knots) {
  if (gs_knots <= 0.0f) {
    return 0;
  }

  constexpr float kNmToKm = 1.852f;
  const float km_per_hour = gs_knots * kNmToKm;
  const float horizon_km =
      km_per_hour * (radar::kAircraftTrackHorizonSec / 3600.0f);
  const float px =
      horizon_km * radar::kGridOuterRadius / radar::kAircraftTrackRefOuterKm *
      radar::kAircraftTrackLengthScale;
  const int len = static_cast<int>(lroundf(px));
  if (len < radar::kAircraftSpeedLineMinPx) {
    return radar::kAircraftSpeedLineMinPx;
  }
  return len;
}

void noseTip(int cx, int cy, float heading_deg, int* tip_x, int* tip_y,
             float scale = 1.0f) {
  constexpr float kDegToRad = 0.01745329252f;
  const float rad = heading_deg * kDegToRad;
  *tip_x = cx + static_cast<int>(lroundf(sinf(rad) * radar::kAircraftNoseLenPx * scale));
  *tip_y = cy - static_cast<int>(lroundf(cosf(rad) * radar::kAircraftNoseLenPx * scale));
}

void drawHeadingTriangle(int cx, int cy, float heading_deg, uint16_t color,
                         float scale = 1.0f) {
  constexpr float kDegToRad = 0.01745329252f;
  const float rad = heading_deg * kDegToRad;
  const float sin_h = sinf(rad);
  const float cos_h = cosf(rad);

  int tip_x = 0;
  int tip_y = 0;
  noseTip(cx, cy, heading_deg, &tip_x, &tip_y, scale);

  const int base_x =
      cx - static_cast<int>(lroundf(sin_h * static_cast<float>(radar::kAircraftTailLenPx) * scale));
  const int base_y =
      cy + static_cast<int>(lroundf(cos_h * static_cast<float>(radar::kAircraftTailLenPx) * scale));

  const int wing_x = static_cast<int>(lroundf(cos_h * radar::kAircraftTailHalfPx * scale));
  const int wing_y = static_cast<int>(lroundf(sin_h * radar::kAircraftTailHalfPx * scale));

  s_draw->fillTriangle(tip_x, tip_y, base_x + wing_x, base_y + wing_y,
                       base_x - wing_x, base_y - wing_y, color);
}

void drawSpeedVector(int cx, int cy, float heading_deg, float track_deg,
                     float gs_knots, uint16_t color, float nose_scale = 1.0f) {
  const int len = speedLineLengthPx(gs_knots);
  if (len <= 0) {
    return;
  }

  int tip_x = 0;
  int tip_y = 0;
  noseTip(cx, cy, heading_deg, &tip_x, &tip_y, nose_scale);

  constexpr float kDegToRad = 0.01745329252f;
  const float rad = track_deg * kDegToRad;
  int ex = tip_x + static_cast<int>(lroundf(sinf(rad) * len));
  int ey = tip_y - static_cast<int>(lroundf(cosf(rad) * len));
  clipPointToOuterRing(tip_x, tip_y, &ex, &ey);
  if (ex == tip_x && ey == tip_y) {
    return;
  }
  s_draw->drawWideLine(tip_x, tip_y, ex, ey, radar::kAircraftTrackLineHalfWidth,
                       color);
}

void applyTagStyle() {
  if (s_tag_use_vlw) {
    displayFontSetSmoothSize(*s_draw, s_tag_vlw_size * s_tag_scale);
  } else {
    displayFontSetBitmap(*s_draw, s_tag_gfx);
  }
}

int tagTypeSpeedGap() {
  return radar::typeSpeedGap(s_draw->textWidth("X X") - s_draw->textWidth("XX"),
                             s_draw->fontHeight(), radar::scalePx(4));
}

int measureTagBlockWidth(const services::adsb::Aircraft& plane) {
  applyTagStyle();
  int max_w = 0;
  if (plane.callsign[0] != '\0') {
    const int w = s_draw->textWidth(plane.callsign);
    if (w > max_w) {
      max_w = w;
    }
  }
  if (plane.type[0] != '\0') {
    int w = s_draw->textWidth(plane.type);
    if (plane.gs_knots > 0.0f) {
      char speed[12];
      snprintf(speed, sizeof(speed), "%.0fKT", plane.gs_knots);
      w += tagTypeSpeedGap() + s_draw->textWidth(speed);
    }
    if (w > max_w) {
      max_w = w;
    }
  }
  if (plane.alt[0] != '\0') {
    const int w = s_draw->textWidth(plane.alt);
    if (w > max_w) {
      max_w = w;
    }
  }
  return max_w;
}

struct TagPlacement {
  size_t plane_index = 0;
  int anchor_x = 0;
  int top = 0;
  int left = 0;
  int right = 0;
  int bottom = 0;
  int marker_x = 0;
  int marker_y = 0;
  bool tag_on_right = false;
  bool tag_centered = false;
  bool tag_below = false;
};

struct CachedTagPlacement {
  char hex[17] = {};
  unsigned long updated_ms = 0;
  TagPlacement placement{};
  bool valid = false;
};

CachedTagPlacement s_cached_tag_placements[services::adsb::kMaxAircraft];
constexpr unsigned long kTagPlacementRepositionMs = 5000UL;

radar::AircraftMarkerBounds aircraftMarkerBounds(int x, int y, bool is_emergency) {
  const float scale = is_emergency ? 1.25f : 1.0f;
  const int half_extent = static_cast<int>(ceilf(
      (radar::kAircraftNoseLenPx + radar::kAircraftTailHalfPx) * scale)) +
      radar::scalePx(3);
  return {x, y, half_extent};
}

bool tagPlacementFitsDisplay(const TagPlacement& placement) {
  const int inset = radar::scalePx(4);
  const int max_coord = radar::kSize - 1 - inset;
  if (placement.left < inset || placement.top < inset ||
      placement.right > max_coord || placement.bottom > max_coord) {
    return false;
  }

  const int radius = radar::kCenterX - inset;
  const int xs[] = {placement.left, placement.right};
  const int ys[] = {placement.top, placement.bottom};
  for (int x : xs) {
    for (int y : ys) {
      const int dx = x - radar::kCenterX;
      const int dy = y - radar::kCenterY;
      if (dx * dx + dy * dy > radius * radius) {
        return false;
      }
    }
  }
  return true;
}

bool rectsOverlap(int left_a, int top_a, int right_a, int bottom_a,
                  int left_b, int top_b, int right_b, int bottom_b,
                  int padding) {
  const int a_left = left_a - padding;
  const int a_top = top_a - padding;
  const int a_right = right_a + padding;
  const int a_bottom = bottom_a + padding;
  const int b_left = left_b - padding;
  const int b_top = top_b - padding;
  const int b_right = right_b + padding;
  const int b_bottom = bottom_b + padding;

  if (a_right < b_left || b_right < a_left) {
    return false;
  }
  if (a_bottom < b_top || b_bottom < a_top) {
    return false;
  }
  return true;
}

int overlapArea(int left_a, int top_a, int right_a, int bottom_a,
                int left_b, int top_b, int right_b, int bottom_b) {
  const int left = std::max(left_a, left_b);
  const int top = std::max(top_a, top_b);
  const int right = std::min(right_a, right_b);
  const int bottom = std::min(bottom_a, bottom_b);
  if (right < left || bottom < top) {
    return 0;
  }
  return (right - left + 1) * (bottom - top + 1);
}

void buildTagPlacementCandidate(int marker_x, int marker_y, int block_w,
                                int block_h, bool tag_on_right,
                                bool tag_centered, bool tag_below,
                                int horizontal_offset, int y_offset,
                                size_t plane_index, TagPlacement* out) {
  const int symbol_half = static_cast<int>(ceilf(
      (radar::kAircraftNoseLenPx + radar::kAircraftTailHalfPx) * s_tag_scale));

  int anchor_x = marker_x;
  if (tag_centered) {
    anchor_x = std::max(block_w / 2 + 1,
                        std::min(anchor_x, radar::kSize - block_w / 2 - 1));
    out->left = anchor_x - block_w / 2;
    out->right = out->left + block_w;
  } else {
    anchor_x = tag_on_right
                   ? (marker_x + symbol_half + radar::kAircraftLabelGapPx +
                      horizontal_offset)
                   : (marker_x - symbol_half - radar::kAircraftLabelGapPx -
                      horizontal_offset);

    if (tag_on_right) {
      anchor_x = std::max(1, std::min(anchor_x, radar::kSize - block_w - 1));
      out->left = anchor_x;
      out->right = anchor_x + block_w;
    } else {
      anchor_x = std::max(block_w + 1, std::min(anchor_x, radar::kSize - 1));
      out->left = anchor_x - block_w;
      out->right = anchor_x;
    }
  }

  int top = tag_centered
                ? (tag_below
                       ? marker_y + symbol_half + radar::kAircraftLabelGapPx
                       : marker_y - symbol_half - radar::kAircraftLabelGapPx -
                             block_h)
                : ((marker_y - block_h / 2) + y_offset);
  top = std::max(1, std::min(top, radar::kSize - block_h - 1));

  out->plane_index = plane_index;
  out->anchor_x = anchor_x;
  out->top = top;
  out->bottom = top + block_h;
  out->marker_x = marker_x;
  out->marker_y = marker_y;
  out->tag_on_right = tag_on_right;
  out->tag_centered = tag_centered;
  out->tag_below = tag_below;
}

radar::TagPlacementScore tagPlacementScore(
    const TagPlacement& candidate, int marker_x, int marker_y,
    const TagPlacement* placed, size_t placed_count,
    const radar::AircraftMarkerBounds* markers, size_t marker_count,
    bool prefer_right, int step, float forward_x, float forward_y) {
  radar::TagPlacementScore score{};
  constexpr int kAvoidPadding = 2;

  for (size_t i = 0; i < placed_count; ++i) {
    if (placed[i].plane_index == candidate.plane_index) {
      continue;
    }
    if (rectsOverlap(candidate.left, candidate.top, candidate.right,
                     candidate.bottom, placed[i].left, placed[i].top,
                     placed[i].right, placed[i].bottom, kAvoidPadding)) {
      ++score.tag_overlap_hits;
      score.tag_overlap_area +=
          overlapArea(candidate.left, candidate.top, candidate.right,
                      candidate.bottom, placed[i].left, placed[i].top,
                      placed[i].right, placed[i].bottom);
    }
  }

  score.marker_overlap_hits = radar::countMarkerOverlaps(
      candidate.left, candidate.top, candidate.right, candidate.bottom, markers, marker_count);

  const int label_center_x = (candidate.left + candidate.right) / 2;
  const int label_center_y = (candidate.top + candidate.bottom) / 2;
  const int dx = label_center_x - marker_x;
  const int dy = label_center_y - marker_y;

  score.distance_sq = dx * dx + dy * dy;

  const float ahead_projection = dx * forward_x + dy * forward_y;
  if (ahead_projection > 0.0f) {
    score.direction_penalty +=
        10000 + static_cast<int>(ahead_projection * 100.0f);
  }
  if (dy < 0) {
    score.direction_penalty += 4000;
  }

  if (!candidate.tag_centered && candidate.tag_on_right != prefer_right) {
    score.side_penalty = step * 40;
  }
  return score;
}

void chooseTagPlacement(int marker_x, int marker_y,
                        const services::adsb::Aircraft& target,
                        size_t plane_index, const TagPlacement* placed,
                        size_t placed_count, const radar::AircraftMarkerBounds* markers,
                        size_t marker_count, TagPlacement* out) {
  initTagLabelMetrics();
  applyTagStyle();

  const int line_h = s_draw->fontHeight();
  const int block_w = measureTagBlockWidth(target);
  const int block_h = line_h * 3;

  const bool prefer_right = marker_x < radar::kCenterX;
  constexpr float kDegToRad = 0.01745329252f;
  const float heading_deg =
      (target.gs_knots > 0.0f) ? target.track_deg : target.nose_deg;
  const float heading_rad = heading_deg * kDegToRad;
  const float forward_x = sinf(heading_rad);
  const float forward_y = -cosf(heading_rad);
  const int step = block_h + radar::scalePx(2);
  const int y_offsets[] = {0, -step, step, -2 * step, 2 * step,
                           -3 * step, 3 * step, -4 * step, 4 * step};
  const int horizontal_offsets[] = {0, block_w};

  bool best_set = false;
  radar::TagPlacementScore best_score{};
  TagPlacement best{};

  auto considerCandidate = [&](const TagPlacement& candidate) {
    if (!tagPlacementFitsDisplay(candidate)) {
      return;
    }
    const radar::TagPlacementScore score =
        tagPlacementScore(candidate, marker_x, marker_y, placed, placed_count,
                          markers, marker_count, prefer_right, step, forward_x, forward_y);
    if (!best_set || radar::isBetterTagPlacementScore(score, best_score)) {
      best = candidate;
      best_score = score;
      best_set = true;
    }
  };
  auto consider = [&](bool tag_on_right, bool tag_centered, bool tag_below,
                      int horizontal_offset, int y_offset) {
    TagPlacement candidate{};
    buildTagPlacementCandidate(marker_x, marker_y, block_w, block_h,
                               tag_on_right, tag_centered, tag_below,
                               horizontal_offset, y_offset, plane_index,
                               &candidate);
    considerCandidate(candidate);
  };

  for (int side_try = 0; side_try < 2; ++side_try) {
    const bool tag_on_right = (side_try == 0) ? prefer_right : !prefer_right;
    for (int xi = 0;
         xi < static_cast<int>(sizeof(horizontal_offsets) /
                               sizeof(horizontal_offsets[0]));
         ++xi) {
      for (int yi = 0;
           yi < static_cast<int>(sizeof(y_offsets) / sizeof(y_offsets[0]));
           ++yi) {
        consider(tag_on_right, false, false, horizontal_offsets[xi],
                   y_offsets[yi]);
      }
    }
  }
  consider(false, true, false, 0, 0);
  consider(false, true, true, 0, 0);

  if (!best_set || best_score.marker_overlap_hits > 0) {
    const int inset = radar::scalePx(4);
    const int grid_step = radar::scalePx(4);
    for (int top = inset; top + block_h < radar::kSize - inset; top += grid_step) {
      for (int left = inset; left + block_w < radar::kSize - inset; left += grid_step) {
        if (radar::countMarkerOverlaps(left, top, left + block_w, top + block_h,
                                       markers, marker_count) != 0) {
          continue;
        }
        TagPlacement candidate{};
        candidate.plane_index = plane_index;
        candidate.left = left;
        candidate.right = left + block_w;
        candidate.top = top;
        candidate.bottom = top + block_h;
        candidate.marker_x = marker_x;
        candidate.marker_y = marker_y;
        candidate.tag_on_right = left + block_w / 2 >= marker_x;
        candidate.anchor_x = candidate.tag_on_right ? candidate.left : candidate.right;
        considerCandidate(candidate);
      }
    }
  }

  if (!best_set) {
    best.plane_index = plane_index;
    best.anchor_x = radar::kCenterX;
    best.left = best.anchor_x - block_w / 2;
    best.right = best.left + block_w;
    best.top = radar::kCenterY - block_h / 2;
    best.bottom = best.top + block_h;
    best.marker_x = marker_x;
    best.marker_y = marker_y;
    best.tag_centered = true;
    best.tag_below = marker_y < radar::kCenterY;
  }

  *out = best;
}

CachedTagPlacement* findCachedTagPlacement(const char* hex) {
  if (hex == nullptr || hex[0] == '\0') {
    return nullptr;
  }
  for (size_t i = 0; i < services::adsb::kMaxAircraft; ++i) {
    if (s_cached_tag_placements[i].valid &&
        strncmp(s_cached_tag_placements[i].hex, hex,
                sizeof(s_cached_tag_placements[i].hex) - 1) == 0) {
      return &s_cached_tag_placements[i];
    }
  }
  return nullptr;
}

CachedTagPlacement* allocateCachedTagPlacement(const char* hex) {
  if (hex == nullptr || hex[0] == '\0') {
    return nullptr;
  }
  if (CachedTagPlacement* cached = findCachedTagPlacement(hex)) {
    return cached;
  }

  size_t replace = 0;
  for (size_t i = 0; i < services::adsb::kMaxAircraft; ++i) {
    if (!s_cached_tag_placements[i].valid) {
      replace = i;
      break;
    }
  }
  if (s_cached_tag_placements[replace].valid) {
    unsigned long oldest = s_cached_tag_placements[0].updated_ms;
    for (size_t i = 1; i < services::adsb::kMaxAircraft; ++i) {
      if (s_cached_tag_placements[i].updated_ms < oldest) {
        oldest = s_cached_tag_placements[i].updated_ms;
        replace = i;
      }
    }
  }
  s_cached_tag_placements[replace].valid = true;
  strncpy(s_cached_tag_placements[replace].hex, hex,
          sizeof(s_cached_tag_placements[replace].hex) - 1);
  s_cached_tag_placements[replace].hex[
      sizeof(s_cached_tag_placements[replace].hex) - 1] = '\0';
  return &s_cached_tag_placements[replace];
}

void chooseStableTagPlacement(int marker_x, int marker_y,
                              const services::adsb::Aircraft& target,
                              size_t plane_index, const TagPlacement* placed,
                              size_t placed_count,
                              const radar::AircraftMarkerBounds* markers,
                              size_t marker_count, TagPlacement* out) {
  const unsigned long now = millis();
  if (CachedTagPlacement* cached = findCachedTagPlacement(target.hex)) {
    if (now - cached->updated_ms < kTagPlacementRepositionMs) {
      TagPlacement translated = cached->placement;
      const int dx = marker_x - cached->placement.marker_x;
      const int dy = marker_y - cached->placement.marker_y;
      translated.left += dx;
      translated.right += dx;
      translated.anchor_x += dx;
      translated.top += dy;
      translated.bottom += dy;
      translated.marker_x = marker_x;
      translated.marker_y = marker_y;
      translated.plane_index = plane_index;
      if (tagPlacementFitsDisplay(translated)) {
        cached->placement = translated;
        *out = translated;
        return;
      }
    }
  }

  chooseTagPlacement(marker_x, marker_y, target, plane_index, placed,
                     placed_count, markers, marker_count, out);
  if (CachedTagPlacement* cached = allocateCachedTagPlacement(target.hex)) {
    cached->placement = *out;
    cached->updated_ms = now;
  }
}

void saveTagPlacementsToCache(
    const TagPlacement* placements, size_t count,
    const services::adsb::Aircraft* planes) {
  const unsigned long now = millis();
  for (size_t i = 0; i < count; ++i) {
    const size_t plane_index = placements[i].plane_index;
    if (plane_index >= services::adsb::kMaxAircraft) {
      continue;
    }
    if (CachedTagPlacement* cached =
            allocateCachedTagPlacement(planes[plane_index].hex)) {
      cached->placement = placements[i];
      cached->updated_ms = now;
    }
  }
}

void optimizeTagPlacements(TagPlacement* placements, size_t first,
                           size_t count,
                           const services::adsb::Aircraft* planes,
                           const radar::AircraftMarkerBounds* markers,
                           size_t marker_count) {
  constexpr int kOptimizationPasses = 2;
  for (int pass = 0; pass < kOptimizationPasses; ++pass) {
    if ((pass % 2) == 0) {
      for (size_t i = first; i < count; ++i) {
        const size_t plane_index = placements[i].plane_index;
        TagPlacement improved{};
        chooseTagPlacement(placements[i].marker_x, placements[i].marker_y,
                           planes[plane_index], plane_index, placements, count,
                           markers, marker_count,
                           &improved);
        placements[i] = improved;
      }
    } else {
      for (size_t i = count; i > first; --i) {
        const size_t placement_index = i - 1;
        const size_t plane_index = placements[placement_index].plane_index;
        TagPlacement improved{};
        chooseTagPlacement(placements[placement_index].marker_x,
                           placements[placement_index].marker_y,
                           planes[plane_index], plane_index, placements, count,
                           markers, marker_count,
                           &improved);
        placements[placement_index] = improved;
      }
    }
  }
}

void drawAircraftTagWithPlacement(const services::adsb::Aircraft& target,
                                  const TagPlacement& placement, bool is_emergency) {
  if (!tagPlacementFitsDisplay(placement)) {
    return;
  }
  initTagLabelMetrics();
  applyTagStyle();

  const uint16_t emergency_red = tft.color565(255, 0, 0);
  const uint16_t leader_color = is_emergency ? emergency_red : altitudeColor(target.alt_ft);

  // Leader line: from tag inner edge midpoint to the aircraft marker.
  {
    const int tag_edge_x =
        placement.tag_centered
            ? (placement.left + placement.right) / 2
            : (placement.tag_on_right ? placement.left : placement.right);
    const int tag_edge_y =
        placement.tag_centered
            ? (placement.tag_below ? placement.top : placement.bottom)
            : ((placement.top + placement.bottom) / 2);
    // Only draw when the line would be visible (not degenerate).
    if (tag_edge_x != placement.marker_x || tag_edge_y != placement.marker_y) {
      s_draw->drawLine(tag_edge_x, tag_edge_y,
                       placement.marker_x, placement.marker_y,
                       leader_color);
    }
  }

  int ly = placement.top;
  const textdatum_t tag_datum =
      placement.tag_centered
          ? textdatum_t::top_center
          : (placement.tag_on_right ? textdatum_t::top_left
                                    : textdatum_t::top_right);
  s_draw->setTextDatum(tag_datum);

  if (target.callsign[0] != '\0') {
    const uint16_t callsign_color = is_emergency ? emergency_red : radar::kColorLabel;
    s_draw->setTextColor(callsign_color, radar::kColorBackground);
    s_draw->drawString(target.callsign, placement.anchor_x, ly);
    
    if (is_emergency || target.route_quality == services::adsb::RouteQuality::kConfirmed) {
      const int text_w = s_draw->textWidth(target.callsign);
      const int underline_y = ly + s_draw->fontHeight() - 2;
      int line_x_start;
      if (placement.tag_centered) {
        line_x_start = placement.anchor_x - text_w / 2;
      } else if (placement.tag_on_right) {
        line_x_start = placement.anchor_x;
      } else {
        line_x_start = placement.anchor_x - text_w;
      }
      const uint16_t underline_color = is_emergency ? emergency_red : TFT_WHITE;
      s_draw->setColor(underline_color);
      s_draw->drawFastHLine(line_x_start, underline_y, text_w, underline_color);
    }
  }
  ly += s_draw->fontHeight();

  // For emergency aircraft, show squawk code instead of type
  if (is_emergency && target.squawk[0] != '\0') {
    s_draw->setTextColor(emergency_red, radar::kColorBackground);
    s_draw->drawString(target.squawk, placement.anchor_x, ly);
  } else if (target.type[0] != '\0') {
    s_draw->setTextColor(radar::kColorTagType, radar::kColorBackground);
    if (target.gs_knots > 0.0f) {
      char speed[12];
      snprintf(speed, sizeof(speed), "%.0fKT", target.gs_knots);
      const int type_width = s_draw->textWidth(target.type);
      const int speed_width = s_draw->textWidth(speed);
      const int gap_width = tagTypeSpeedGap();
      const radar::TypeSpeedPositions positions = radar::typeSpeedPositions(
          placement.anchor_x, type_width, speed_width, gap_width,
          placement.tag_centered, placement.tag_on_right);
      if (placement.tag_centered) {
        s_draw->setTextDatum(textdatum_t::top_left);
        s_draw->drawString(target.type, positions.type_x, ly);
        s_draw->setTextColor(groundSpeedColor(target.gs_knots), radar::kColorBackground);
        s_draw->drawString(speed, positions.speed_x, ly);
        s_draw->setTextDatum(tag_datum);
      } else if (placement.tag_on_right) {
        s_draw->drawString(target.type, positions.type_x, ly);
        s_draw->setTextColor(groundSpeedColor(target.gs_knots), radar::kColorBackground);
        s_draw->drawString(speed, positions.speed_x, ly);
      } else {
        s_draw->setTextColor(groundSpeedColor(target.gs_knots), radar::kColorBackground);
        s_draw->drawString(speed, positions.speed_x, ly);
        s_draw->setTextColor(radar::kColorTagType, radar::kColorBackground);
        s_draw->drawString(target.type, positions.type_x, ly);
      }
    } else {
      s_draw->drawString(target.type, placement.anchor_x, ly);
    }
  }
  ly += s_draw->fontHeight();

  if (target.alt[0] != '\0') {
    const uint16_t alt_color = is_emergency ? emergency_red : altitudeColor(target.alt_ft);
    s_draw->setTextColor(alt_color, radar::kColorBackground);
    s_draw->drawString(target.alt, placement.anchor_x, ly);
  }
}

struct AircraftDrawItem {
  size_t index = 0;
  int x = 0;
  int y = 0;
  int dist_sq = 0;
};

struct BeyondDotDrawItem {
  int x = 0;
  int y = 0;
  int dist_sq = 0;
  int32_t alt_ft = -1;
};

// Sort low-altitude first so higher aircraft are drawn on top.
void sortDrawItemsLowAltFirst(AircraftDrawItem* items, size_t count,
                               const services::adsb::Aircraft* planes) {
  for (size_t i = 1; i < count; ++i) {
    const AircraftDrawItem key = items[i];
    const int32_t key_alt =
        (planes[key.index].alt_ft < 0) ? INT32_MIN : planes[key.index].alt_ft;
    size_t j = i;
    while (j > 0) {
      const int32_t prev_alt_raw = planes[items[j - 1].index].alt_ft;
      const int32_t prev_alt = (prev_alt_raw < 0) ? INT32_MIN : prev_alt_raw;
      if (prev_alt <= key_alt) {
        break;
      }
      items[j] = items[j - 1];
      --j;
    }
    items[j] = key;
  }
}

void sortBeyondDotsFarFirst(BeyondDotDrawItem* items, size_t count) {
  for (size_t i = 1; i < count; ++i) {
    const BeyondDotDrawItem key = items[i];
    size_t j = i;
    while (j > 0 && items[j - 1].dist_sq < key.dist_sq) {
      items[j] = items[j - 1];
      --j;
    }
    items[j] = key;
  }
}

void drawAircraft() {
  initLabelMetrics();

  size_t n = 0;
  const services::adsb::Aircraft* planes = refreshAircraftSnapshot(&n);
  const float draw_max_km = radar::fetchRadiusKm();

  AircraftDrawItem items[services::adsb::kMaxAircraft];
  AircraftDrawItem emergency_items[services::adsb::kMaxAircraft];
  BeyondDotDrawItem dots[services::adsb::kMaxAircraft];
  radar::AircraftMarkerBounds markers[services::adsb::kMaxAircraft];
  size_t draw_count = 0;
  size_t emergency_count = 0;
  size_t dot_count = 0;
  size_t marker_count = 0;

  // Debug: show if emergency test is active
  if (s_emergency_test_hex[0]) {
    static unsigned long last_debug_ms = 0;
    if (millis() - last_debug_ms > 2000) {
      PR_SERIAL.printf("[emergency] Test hex active: %s\n", s_emergency_test_hex);
      last_debug_ms = millis();
    }
  }

  for (size_t i = 0; i < n; ++i) {
    float dx_km = 0.0f;
    float dy_km = 0.0f;
    float dist_km = 0.0f;
    offsetKmFromCenter(planes[i].lat, planes[i].lon, &dx_km, &dy_km, &dist_km);

    // If cached data came from an older, wider fetch range, do not keep
    // rendering those distant targets after the user tightens the range.
    if (dist_km > draw_max_km) {
      continue;
    }

    const bool is_emergency = isEmergencySquawk(planes[i].squawk) || isTestEmergency(planes[i].hex);
    if (is_emergency && s_emergency_test_hex[0]) {
      // Debug: show which test aircraft was detected
      static unsigned long last_test_debug_ms = 0;
      if (millis() - last_test_debug_ms > 1000) {
        PR_SERIAL.printf("[emergency] Matched test aircraft: %s (callsign: %s, squawk: %s)\n", 
                      planes[i].hex, planes[i].callsign, planes[i].squawk);
        last_test_debug_ms = millis();
      }
    }

    if (isInsideOuterRingKm(dist_km)) {
      int x = 0;
      int y = 0;
      latLonToScreen(planes[i].lat, planes[i].lon, &x, &y);
      
      AircraftDrawItem item;
      item.index = i;
      item.x = x;
      item.y = y;
      item.dist_sq = distSqFromCenter(x, y);
      markers[marker_count++] = aircraftMarkerBounds(x, y, is_emergency);
      
      if (is_emergency) {
        emergency_items[emergency_count++] = item;
      } else {
        items[draw_count++] = item;
      }
      continue;
    }

    int dot_x = 0;
    int dot_y = 0;
    if (!beyondRingEdgeDotFromLatLon(planes[i].lat, planes[i].lon, &dot_x,
                                     &dot_y)) {
      continue;
    }
    dots[dot_count].x = dot_x;
    dots[dot_count].y = dot_y;
    dots[dot_count].dist_sq = distSqFromCenter(dot_x, dot_y);
    dots[dot_count].alt_ft = planes[i].alt_ft;
    ++dot_count;
    markers[marker_count++] = {dot_x, dot_y,
                               radar::kBeyondRingDotRadiusPx + radar::scalePx(3)};
  }

  sortBeyondDotsFarFirst(dots, dot_count);
  for (size_t d = 0; d < dot_count; ++d) {
    drawBeyondRingDot(dots[d].x, dots[d].y, altitudeColor(dots[d].alt_ft));
  }

  // Draw normal aircraft first
  sortDrawItemsLowAltFirst(items, draw_count, planes);
  TagPlacement placed_tags[services::adsb::kMaxAircraft];
  size_t placed_tag_count = 0;
  for (size_t d = 0; d < draw_count; ++d) {
    const size_t i = items[d].index;
    const int x = items[d].x;
    const int y = items[d].y;
    const uint16_t aircraft_color = altitudeColor(planes[i].alt_ft);
    drawSpeedVector(x, y, planes[i].nose_deg, planes[i].track_deg,
                    planes[i].gs_knots, aircraft_color);
    drawHeadingTriangle(x, y, planes[i].nose_deg, aircraft_color);

    TagPlacement placement{};
    chooseStableTagPlacement(x, y, planes[i], i, placed_tags,
                             placed_tag_count, markers, marker_count, &placement);
    placed_tags[placed_tag_count] = placement;
    ++placed_tag_count;
  }
  optimizeTagPlacements(placed_tags, 0, placed_tag_count, planes, markers, marker_count);
  saveTagPlacementsToCache(placed_tags, placed_tag_count, planes);
  for (size_t t = 0; t < placed_tag_count; ++t) {
    drawAircraftTagWithPlacement(planes[placed_tags[t].plane_index],
                                 placed_tags[t], false);
  }

  // Drive buzzer in sync with emergency blink, silence it if no emergencies
  s_has_emergency = (emergency_count > 0);
  updateEmergencyBuzzer(s_has_emergency);

  // Draw emergency aircraft last (on top) - symbol 25% larger, always solid red, tag blinks fast
  if (emergency_count > 0) {
    sortDrawItemsLowAltFirst(emergency_items, emergency_count, planes);
    const bool tag_visible = shouldBlinkEmergencyTag();
    const size_t first_emergency_tag = placed_tag_count;
    s_tag_scale = 1.25f;  // Emergency tags 25% larger
    for (size_t d = 0; d < emergency_count; ++d) {
      const size_t i = emergency_items[d].index;
      const int x = emergency_items[d].x;
      const int y = emergency_items[d].y;
      const uint16_t emergency_red = tft.color565(255, 0, 0);
      // Always draw aircraft symbol and speed vector solid (25% larger triangle)
      drawSpeedVector(x, y, planes[i].nose_deg, planes[i].track_deg,
                      planes[i].gs_knots, emergency_red, 1.25f);
      drawHeadingTriangle(x, y, planes[i].nose_deg, emergency_red, 1.25f);

      // Only blink the data tag
      if (tag_visible) {
        TagPlacement placement{};
        chooseStableTagPlacement(x, y, planes[i], i, placed_tags,
                                 placed_tag_count, markers, marker_count,
                                 &placement);
        placed_tags[placed_tag_count] = placement;
        ++placed_tag_count;
      }
    }
    if (tag_visible) {
      optimizeTagPlacements(placed_tags, first_emergency_tag,
                            placed_tag_count, planes, markers, marker_count);
      saveTagPlacementsToCache(placed_tags, placed_tag_count, planes);
      for (size_t t = first_emergency_tag; t < placed_tag_count; ++t) {
        drawAircraftTagWithPlacement(planes[placed_tags[t].plane_index],
                                     placed_tags[t], true);
      }
    }
    s_tag_scale = 1.0f;  // Reset scale
  }
}

void applyCardinalStyle() {
  if (s_cardinal_use_vlw) {
    displayFontSetSmoothSize(*s_draw, s_cardinal_vlw_size);
  } else {
    displayFontSetBitmap(*s_draw, s_cardinal_gfx);
  }
}

void applyScaleStyle() {
  if (s_scale_use_vlw) {
    displayFontSetSmoothSize(*s_draw, s_scale_vlw_size);
  } else {
    displayFontSetBitmap(*s_draw, s_scale_gfx);
  }
}

void applyClockNumberStyle() {
  s_draw->setTextSize(1);
  if (s_clock_use_vlw) {
    displayFontSetSmoothSize(*s_draw, s_clock_vlw_size);
  } else {
    displayFontSetBitmap(*s_draw, s_clock_gfx);
    s_draw->setTextSize(1);
  }
}

void applyClockAircraftCountStyle() {
  displayFontSetBitmap(*s_draw, s_clock_gfx);
  s_draw->setTextSize(1);
}

void drawCardinalLabel(const char* text, int x, int y, textdatum_t datum) {
  constexpr float kCardinalBoost = 1.2f;
  if (s_cardinal_use_vlw) {
    displayFontSetSmoothSize(*s_draw, s_cardinal_vlw_size * kCardinalBoost);
  } else {
    applyCardinalStyle();
  }
  s_draw->setTextDatum(datum);
  s_draw->setTextColor(radar::kColorLabel, radar::kColorBackground);
  s_draw->drawString(text, x, y);
}

void drawScaleLabelWithBackground(const char* text, int x, int y,
                                  textdatum_t datum, bool flash_active) {
  constexpr float kRangeLabelScale = 2.0f;
  if (s_scale_use_vlw) {
    displayFontSetSmoothSize(*s_draw, s_scale_vlw_size * kRangeLabelScale);
  } else {
    displayFontSetBitmap(*s_draw, s_scale_gfx);
    s_draw->setTextSize(2);
  }
  s_draw->setTextDatum(datum);

  const int tw = s_draw->textWidth(text);
  const int th = s_draw->fontHeight();
  constexpr int kPadX = 3;
  constexpr int kPadY = 2;

  if (datum == textdatum_t::middle_right) {
    // Keep enlarged range label fully visible at the right edge.
    const int safe_right = radar::kSize - 1 - kPadX;
    if (x > safe_right) {
      x = safe_right;
    }
  } else if (datum == textdatum_t::middle_left) {
    // Keep enlarged labels fully visible at the left edge.
    const int safe_left = kPadX;
    if (x < safe_left) {
      x = safe_left;
    }
  }

  int left = x - tw - kPadX;
  if (datum == textdatum_t::middle_left) {
    left = x - kPadX;
  }
  const int top = y - th / 2 - kPadY;

  s_draw->fillRect(left, top, tw + kPadX * 2, th + kPadY * 2,
                   radar::kColorBackground);
  s_draw->setTextColor(flash_active ? radar::kColorLabel : radar::kColorGrid,
                       radar::kColorBackground);
  s_draw->drawString(text, x, y);
}

void drawGridRing(int cx, int cy, int r, uint16_t color) {
  if (r <= 0) {
    return;
  }
  const int thickness =
      std::max(1, static_cast<int>(radar::kGridStrokeHalfWidth * 2.0f));
  for (int i = 0; i < thickness && r - i > 0; ++i) {
    s_draw->drawCircle(cx, cy, r - i, color);
  }
}

void drawRings(int cx, int cy, int outer_radius) {
  const bool alarm_muted_active = radar::isAlarmActive() && radar::isAlarmMuted();
  const uint16_t alarm_ring_color = tft.color565(255, 165, 0);  // Default alarm gold/orange

  float sweep_deg = 0.0f;
  unsigned long minute_index = millis() / 60000UL;
  if (timeSync_isSynced()) {
    const uint64_t utc_ms = timeSync_getUnixTimeMs();
    const time_t local_sec =
        tzCalc_getLocalTimeFromCache(static_cast<time_t>(utc_ms / 1000ULL));
    const int second_of_minute = static_cast<int>((local_sec % 60 + 60) % 60);
    const float subsecond = static_cast<float>(utc_ms % 1000ULL) / 1000.0f;
    sweep_deg = (static_cast<float>(second_of_minute) + subsecond) * 6.0f;
    minute_index = static_cast<unsigned long>(local_sec / 60);
  } else {
    const unsigned long ms_in_minute = millis() % 60000UL;
    sweep_deg = (static_cast<float>(ms_in_minute) / 1000.0f) * 6.0f;
  }
  const bool erase_phase = (minute_index % 2UL) == 0UL;

  auto drawMutedSweepRing = [&](int ring_r) {
    constexpr float kPi = 3.14159265359f;
    constexpr float kStepDeg = 2.0f;
    for (float deg = 0.0f; deg < 360.0f; deg += kStepDeg) {
      const float mid_deg = deg + (kStepDeg * 0.5f);
      const bool passed = (mid_deg <= sweep_deg);
      const bool visible = erase_phase ? !passed : passed;
      if (!visible) {
        continue;
      }

      const float a0 = (deg - 90.0f) * kPi / 180.0f;
      const float a1 = ((deg + kStepDeg) - 90.0f) * kPi / 180.0f;
      const int x0 = cx + static_cast<int>(lroundf(cosf(a0) * ring_r));
      const int y0 = cy + static_cast<int>(lroundf(sinf(a0) * ring_r));
      const int x1 = cx + static_cast<int>(lroundf(cosf(a1) * ring_r));
      const int y1 = cy + static_cast<int>(lroundf(sinf(a1) * ring_r));
      s_draw->drawWideLine(x0, y0, x1, y1, 1.0f, alarm_ring_color);
    }
  };

  for (int i = 1; i <= radar::kRingCount; ++i) {
    const int r = (outer_radius * i) / radar::kRingCount;
    // Outermost ring uses alarm color if alarm is enabled
    uint16_t ring_color = radar::kColorGrid;
    if (i == radar::kRingCount && radar::alarmEnabled() && !alarm_muted_active) {
      ring_color = alarm_ring_color;
    }
    if (i == radar::kRingCount && radar::alarmEnabled() && alarm_muted_active) {
      drawMutedSweepRing(r);
      const int thickness =
          std::max(1, static_cast<int>(radar::kGridStrokeHalfWidth * 2.0f));
      for (int t = 1; t < thickness && (r - t) > 0; ++t) {
        drawMutedSweepRing(r - t);
      }
    } else {
      drawGridRing(cx, cy, r, ring_color);
    }
  }
  
  // Draw alarm time tick mark on outermost ring if alarm is enabled
  if (radar::alarmEnabled()) {
    const char* alarm_time_str = radar::alarmTime();
    int alarm_hours = 0, alarm_minutes = 0;
    if (alarm_time_str && strlen(alarm_time_str) >= 5) {
      sscanf(alarm_time_str, "%d:%d", &alarm_hours, &alarm_minutes);
    }
    
    const float kPi = 3.14159265359f;
    float alarm_deg = (alarm_hours % 12 + alarm_minutes / 60.0f) * 30.0f;
    float alarm_angle = (alarm_deg - 90.0f) * kPi / 180.0f;
    
    const int outer_r = outer_radius;
    const int tick_len = 16;  // Longer tick for better visibility
    const int half_tick = tick_len / 2;  // Extend equally inside and outside
    const int x0 = cx + static_cast<int>(cosf(alarm_angle) * (outer_r - half_tick));
    const int y0 = cy + static_cast<int>(sinf(alarm_angle) * (outer_r - half_tick));
    const int x1 = cx + static_cast<int>(cosf(alarm_angle) * (outer_r + half_tick));
    const int y1 = cy + static_cast<int>(sinf(alarm_angle) * (outer_r + half_tick));
    s_draw->drawWideLine(x0, y0, x1, y1, 4.0f, alarm_ring_color);  // Match ring color
  }

  // Draw night mode start/end ticks and connecting arc on the outside of the outer ring.
  if (radar::nightModeEnabled()) {
    int start_hour = 0;
    int start_minute = 0;
    int end_hour = 0;
    int end_minute = 0;
    const bool have_start =
        parseTimeString(radar::nightModeStart(), start_hour, start_minute);
    const bool have_end =
        parseTimeString(radar::nightModeEnd(), end_hour, end_minute);

    if (have_start && have_end) {
      const float kPi = 3.14159265359f;
      const float start_deg =
          (start_hour % 12 + start_minute / 60.0f) * 30.0f;
      const float end_deg =
          (end_hour % 12 + end_minute / 60.0f) * 30.0f;
      const float start_angle = (start_deg - 90.0f) * kPi / 180.0f;
      const float end_angle = (end_deg - 90.0f) * kPi / 180.0f;

      const int tick_len = 16;  // Match alarm tick size.
      const int half_tick = tick_len / 2;
      const int arc_radius = outer_radius + half_tick + 3;
      const uint16_t night_color = tft.color565(255, 0, 0);

      auto drawNightTick = [&](float angle) {
        const int x0 = cx + static_cast<int>(cosf(angle) * (outer_radius - half_tick));
        const int y0 = cy + static_cast<int>(sinf(angle) * (outer_radius - half_tick));
        const int x1 = cx + static_cast<int>(cosf(angle) * (outer_radius + half_tick));
        const int y1 = cy + static_cast<int>(sinf(angle) * (outer_radius + half_tick));
        s_draw->drawWideLine(x0, y0, x1, y1, 4.0f, night_color);
      };

      // Follow clockwise progression from start tick to end tick.
      float delta_deg = end_deg - start_deg;
      if (delta_deg < 0.0f) {
        delta_deg += 360.0f;
      }

      const int segments = std::max(1, static_cast<int>(delta_deg / 4.0f));
      int prev_x = cx + static_cast<int>(cosf(start_angle) * arc_radius);
      int prev_y = cy + static_cast<int>(sinf(start_angle) * arc_radius);
      for (int i = 1; i <= segments; ++i) {
        const float t = static_cast<float>(i) / static_cast<float>(segments);
        const float deg = start_deg + delta_deg * t;
        const float a = (deg - 90.0f) * kPi / 180.0f;
        const int x = cx + static_cast<int>(cosf(a) * arc_radius);
        const int y = cy + static_cast<int>(sinf(a) * arc_radius);
        s_draw->drawWideLine(prev_x, prev_y, x, y, 1.0f, night_color);
        prev_x = x;
        prev_y = y;
      }

      drawNightTick(start_angle);
      drawNightTick(end_angle);
    }
  }
}

void drawCrosshairs(int cx, int cy, int radius, uint16_t color) {
  s_draw->drawWideLine(cx, cy - radius, cx, cy + radius,
                       radar::kGridStrokeHalfWidth, color);
  s_draw->drawWideLine(cx - radius, cy, cx + radius, cy,
                       radar::kGridStrokeHalfWidth, color);
}

void drawCenterDot(int cx, int cy) {
  s_draw->fillCircle(cx, cy, radar::kCenterDotRadius, radar::kColorCenter);
}

void applyLocationLabelStyle() {
  constexpr float kLocationLabelVlwScale = 0.85f;
  if (s_cardinal_use_vlw) {
    displayFontSetSmoothSize(*s_draw, s_cardinal_vlw_size * kLocationLabelVlwScale);
  } else {
    displayFontSetBitmap(*s_draw, &fonts::FreeSans9pt7b);
  }
}

bool locationLabelBounds(int cx, int cy, runway::LabelRect* bounds) {
  const auto center = services::location::displayCenter();
  if (center.name[0] == '\0') return false;
  applyLocationLabelStyle();
  const int width = s_draw->textWidth(center.name);
  const int height = s_draw->fontHeight();
  *bounds = {cx - width / 2 - 2, cy - radar::kCenterDotRadius - 2 - height - 2,
             width + 4, height + 4};
  return true;
}

// Tiny always-on label above the center dot naming the active saved location.
void drawLocationLabel(int cx, int cy) {
  const auto center = services::location::displayCenter();
  const char* name = center.name;
  if (name[0] == '\0') return;
  applyLocationLabelStyle();
  s_draw->setTextDatum(textdatum_t::bottom_center);
  s_draw->setTextColor(radar::kColorGrid, radar::kColorBackground);
  s_draw->drawString(name, cx, cy - radar::kCenterDotRadius - 2);
  s_draw->setTextDatum(textdatum_t::top_left);
}

void drawCardinalLabels() {
  const int cx = radar::kCenterX;
  const int cy = radar::kCenterY;
  const int edge = radar::kSize - 1;

  drawCardinalLabel("N", cx, radar::kCardinalNorthOffsetY, textdatum_t::top_center);
  drawCardinalLabel("S", cx, edge + radar::kCardinalSouthOffsetY,
                    textdatum_t::bottom_center);
  drawCardinalLabel("W", radar::kCardinalSideInsetPx, cy,
                    textdatum_t::middle_left);
  drawCardinalLabel("E", edge - radar::kCardinalSideInsetPx, cy,
                    textdatum_t::middle_right);
}

void drawHourTicks(int cx, int cy, int outer_radius) {
  const float kPi = 3.14159265359f;
  constexpr int kTickOuterInsetPx = 3;
  constexpr int kTickLengthPx = 14;
  const int outer_r = outer_radius - kTickOuterInsetPx;
  const int inner_r = outer_r - kTickLengthPx;

  for (int h = 0; h < 12; ++h) {
    // Skip cardinal directions where N/E/S/W labels already sit.
    if ((h % 3) == 0) {
      continue;
    }

    const float deg = static_cast<float>(h) * 30.0f;
    const float a = (deg - 90.0f) * kPi / 180.0f;
    const int x0 = cx + static_cast<int>(lroundf(cosf(a) * inner_r));
    const int y0 = cy + static_cast<int>(lroundf(sinf(a) * inner_r));
    const int x1 = cx + static_cast<int>(lroundf(cosf(a) * outer_r));
    const int y1 = cy + static_cast<int>(lroundf(sinf(a) * outer_r));
    s_draw->drawWideLine(x0, y0, x1, y1, 2.0f, radar::kColorGrid);
  }
}

void drawTimeEdgeMarkers(int cx, int cy, int outer_radius) {
  if (radar::clockOnlyModeEnabled()) {
    return;
  }

  int hours = 12;
  int minutes = 0;
  if (timeSync_isSynced()) {
    const time_t utc_time = timeSync_getUnixTime();
    const time_t local_time = tzCalc_getLocalTimeFromCache(utc_time);
    struct tm* tm_info = localtime(&local_time);
    if (tm_info == nullptr) {
      return;
    }
    hours = tm_info->tm_hour;
    minutes = tm_info->tm_min;
  }

  // Clock angles with 12 at top.
  const float hour_deg = (hours % 12 + minutes / 60.0f) * 30.0f;
  const float minute_deg = minutes * 6.0f;

  const float kPi = 3.14159265359f;
  const auto markerPos = [&](float deg, int* out_x, int* out_y) {
    const float a = (deg - 90.0f) * kPi / 180.0f;
    const int marker_r = outer_radius - 4;
    int x = cx + static_cast<int>(cosf(a) * marker_r);
    int y = cy + static_cast<int>(sinf(a) * marker_r);

    // Keep text safely visible at the panel edge.
    if (x < 8) x = 8;
    if (x > radar::kSize - 9) x = radar::kSize - 9;
    if (y < 8) y = 8;
    if (y > radar::kSize - 9) y = radar::kSize - 9;

    *out_x = x;
    *out_y = y;
  };

  int hx = 0;
  int hy = 0;
  int mx = 0;
  int my = 0;
  markerPos(hour_deg, &hx, &hy);
  markerPos(minute_deg, &mx, &my);

  if (s_cardinal_use_vlw) {
    displayFontSetSmoothSize(*s_draw, s_cardinal_vlw_size * 1.5f);
  } else {
    displayFontSetBitmap(*s_draw, &fonts::FreeSansBold18pt7b);
  }
  s_draw->setTextDatum(textdatum_t::middle_center);
  const uint16_t hm_color = config::kDisplayRgbOrder
                                ? tft.color565(255, 160, 80)
                                : tft.color565(80, 160, 255);
  s_draw->setTextColor(hm_color, radar::kColorBackground);
  s_draw->drawString("H", hx, hy);
  s_draw->drawString("M", mx, my);
}

void edgeMarkerPos(int cx, int cy, int outer_radius, float deg, int* out_x,
                   int* out_y, bool clamp_edges = true) {
  const float kPi = 3.14159265359f;
  const float a = (deg - 90.0f) * kPi / 180.0f;
  const int marker_r = outer_radius - 4;
  int x = cx + static_cast<int>(cosf(a) * marker_r);
  int y = cy + static_cast<int>(sinf(a) * marker_r);

  if (clamp_edges) {
    if (x < 8) x = 8;
    if (x > radar::kSize - 9) x = radar::kSize - 9;
    if (y < 8) y = 8;
    if (y > radar::kSize - 9) y = radar::kSize - 9;
  }

  *out_x = x;
  *out_y = y;
}

void restoreOrDrawSweepLine(int x0, int y0, int x1, int y1,
                            bool restore_from_bg, uint16_t draw_color) {
  if (!restore_from_bg) {
    tft.drawWideLine(x0, y0, x1, y1, 2.5f, draw_color);
    return;
  }

  uint16_t* radar_bg = nullptr;
  const bool can_use_radar_bg = s_radar_bg_ready && !s_radar_bg_dirty &&
                                s_radar_bg.getBuffer() != nullptr;
  const bool can_use_frame_bg = s_frame_ready;
  if (can_use_radar_bg) {
    radar_bg = static_cast<uint16_t*>(s_radar_bg.getBuffer());
  }
  if (!can_use_radar_bg && !can_use_frame_bg) {
    return;
  }

  int dx = abs(x1 - x0);
  int sx = x0 < x1 ? 1 : -1;
  int dy = -abs(y1 - y0);
  int sy = y0 < y1 ? 1 : -1;
  int err = dx + dy;

  // Erase previous sweep directly from the latest frame source.
  constexpr int kHalfWidth = 2;

  while (true) {
    for (int oy = -kHalfWidth; oy <= kHalfWidth; ++oy) {
      for (int ox = -kHalfWidth; ox <= kHalfWidth; ++ox) {
        const int px = x0 + ox;
        const int py = y0 + oy;
        if (px < 0 || py < 0 || px >= radar::kSize || py >= radar::kSize) {
          continue;
        }

        uint16_t color = radar::kColorBackground;
        if (can_use_radar_bg && radar_bg != nullptr) {
          color = radar_bg[py * radar::kSize + px];
        } else {
          color = s_frame.readPixel(px, py);
        }
        tft.drawPixel(px, py, color);
      }
    }

    if (x0 == x1 && y0 == y1) {
      break;
    }
    const int e2 = 2 * err;
    if (e2 >= dy) {
      err += dy;
      x0 += sx;
    }
    if (e2 <= dx) {
      err += dx;
      y0 += sy;
    }
  }
}

void updateSecondSweepLine(int new_x, int new_y) {
  // If we cannot sample a background source, fall back to a full refresh.
  if ((!s_radar_bg_ready || s_radar_bg_dirty) && !s_frame_ready) {
    radarDisplayRefreshAircraft();
    return;
  }

  const uint16_t sweep_color = radar::kColorGrid;
  if (s_prev_second_valid) {
    restoreOrDrawSweepLine(radar::kCenterX, radar::kCenterY,
                           s_prev_second_x, s_prev_second_y,
                           true, 0);
  }

  // Draw a bright, smooth sweep arm.
  restoreOrDrawSweepLine(radar::kCenterX, radar::kCenterY,
                         new_x, new_y, false, sweep_color);

  s_prev_second_x = new_x;
  s_prev_second_y = new_y;
  s_prev_second_valid = true;
}

int scaleLabelAnchorX(int cx, int outer_radius) {
  return cx + outer_radius - radar::kScaleGapFromOuterRing;
}

void drawScaleLabel(int cx, int cy, int outer_radius) {
  char scale_label[12];
  radar::formatCurrentRing3Label(scale_label, sizeof(scale_label));
  const bool flash_active = millis() < s_range_flash_until_ms;
  drawScaleLabelWithBackground(scale_label,
                               scaleLabelAnchorX(cx, outer_radius), cy,
                               textdatum_t::middle_right, flash_active);
}

void drawAircraftCountLabel(int cy, size_t aircraft_count) {
  char count_label[12];
  snprintf(count_label, sizeof(count_label), "AC:%u",
           static_cast<unsigned>(aircraft_count));
  const int ac_x = radar::kCardinalSideInsetPx + 34;
  drawScaleLabelWithBackground(count_label, ac_x, cy,
                               textdatum_t::middle_left, false);
}

void drawAdsbFeedNotice(bool stale_only = false) {
  const services::adsb::Stats stats = services::adsb::getStats();
  const bool stale = services::adsb::isSnapshotStale(stats);
  const bool has_transport_issue =
      stats.consecutive_fetch_failures >= 2 &&
      stats.last_aircraft_count == 0;
  if (!stale && (stale_only || !has_transport_issue)) {
    return;
  }

  const char* line1 = stale ? "ADS-B DATA STALE" : "ADS-B FEED ERROR";
  char line2[40];
  if (stale) {
    const uint64_t age = stats.aircraft_snapshot_age_sec;
    if (age < 60) {
      snprintf(line2, sizeof(line2), "Last update: %llu sec ago",
               static_cast<unsigned long long>(age));
    } else if (age < 3600) {
      snprintf(line2, sizeof(line2), "Last update: %llu min ago",
               static_cast<unsigned long long>(age / 60));
    } else {
      snprintf(line2, sizeof(line2), "Last update: %llu hr ago",
               static_cast<unsigned long long>(age / 3600));
    }
  } else if (stats.last_status_message[0] != '\0') {
    strlcpy(line2, stats.last_status_message, sizeof(line2));
  } else {
    snprintf(line2, sizeof(line2), "HTTP %ld, fail x%lu",
             static_cast<long>(stats.last_http_code),
             static_cast<unsigned long>(stats.consecutive_fetch_failures));
  }

  const uint16_t fill = tft.color565(90, 0, 0);
  const uint16_t edge = tft.color565(255, 96, 96);

  displayFontSetBitmap(*s_draw, &fonts::FreeSansBold12pt7b);
  s_draw->setTextSize(1);
  s_draw->setTextDatum(textdatum_t::top_center);

  const int line1_w = s_draw->textWidth(line1);
  const int line2_w = s_draw->textWidth(line2);
  const int text_w = std::max(line1_w, line2_w);
  const int line_h = s_draw->fontHeight();
  constexpr int kPadX = 10;
  constexpr int kPadY = 6;
  constexpr int kGapY = 2;
  const int box_w = text_w + (kPadX * 2);
  const int box_h = line_h * 2 + kGapY + (kPadY * 2);
  const int box_x = (radar::kSize - box_w) / 2;
  const int box_y = radar::kCenterY + radar::kGridOuterRadius - box_h - 22;

  s_draw->fillRoundRect(box_x, box_y, box_w, box_h, 10, fill);
  s_draw->drawRoundRect(box_x, box_y, box_w, box_h, 10, edge);
  s_draw->setTextColor(edge, fill);
  s_draw->drawString(line1, radar::kCenterX, box_y + kPadY);
  s_draw->drawString(line2, radar::kCenterX, box_y + kPadY + line_h + kGapY);
  s_draw->setTextDatum(textdatum_t::top_left);
}

// Briefly banners the active location's name near the top of the radar
// screen after a new location is selected from the picker.
void drawLocationNameOverlay() {
  if (millis() >= s_location_overlay_until_ms || s_location_overlay_name[0] == '\0') {
    return;
  }

  const uint16_t fill = tft.color565(20, 45, 80);
  const uint16_t edge = tft.color565(120, 195, 255);

  displayFontSetBitmap(*s_draw, &fonts::FreeSansBold12pt7b);
  s_draw->setTextSize(1);
  s_draw->setTextDatum(textdatum_t::top_center);

  const int text_w = s_draw->textWidth(s_location_overlay_name);
  const int line_h = s_draw->fontHeight();
  constexpr int kPadX = 14;
  constexpr int kPadY = 6;
  const int box_w = text_w + (kPadX * 2);
  const int box_h = line_h + (kPadY * 2);
  const int box_x = (radar::kSize - box_w) / 2;
  const int box_y = 36;

  s_draw->fillRoundRect(box_x, box_y, box_w, box_h, 10, fill);
  s_draw->drawRoundRect(box_x, box_y, box_w, box_h, 10, edge);
  s_draw->setTextColor(edge, fill);
  s_draw->drawString(s_location_overlay_name, radar::kCenterX, box_y + kPadY);
  s_draw->setTextDatum(textdatum_t::top_left);
}

// Draw a 12-digit clock face with hour/minute/second hands
void drawClockFace(int cx, int cy, int radius, time_t localTime, bool tickSecond,
                   size_t aircraft_count) {
  const DrawScope scope(*s_draw);
  const float kPi = 3.14159265359f;  // Declare kPi early for use throughout function

  auto pointToSegmentDistance = [](float px, float py, float x1, float y1,
                                   float x2, float y2) -> float {
    const float vx = x2 - x1;
    const float vy = y2 - y1;
    const float wx = px - x1;
    const float wy = py - y1;
    const float c1 = wx * vx + wy * vy;
    if (c1 <= 0.0f) {
      const float dx = px - x1;
      const float dy = py - y1;
      return sqrtf(dx * dx + dy * dy);
    }
    const float c2 = vx * vx + vy * vy;
    if (c2 <= c1) {
      const float dx = px - x2;
      const float dy = py - y2;
      return sqrtf(dx * dx + dy * dy);
    }
    const float t = c1 / c2;
    const float proj_x = x1 + t * vx;
    const float proj_y = y1 + t * vy;
    const float dx = px - proj_x;
    const float dy = py - proj_y;
    return sqrtf(dx * dx + dy * dy);
  };
  
  // Extract hours, minutes, seconds from local time
  struct tm *tm_info = localtime(&localTime);
  int hours = tm_info->tm_hour;
  int minutes = tm_info->tm_min;
  int seconds = tm_info->tm_sec;
  
  s_draw->setTextColor(radar::kColorLabel, radar::kColorBackground);
  s_draw->setTextDatum(textdatum_t::middle_center);

  // Calculate hand angles (in radians, with 12 o'clock = -π/2)
  // Hour hand: 360° in 12 hours = 30° per hour, plus minute offset
  float hour_angle = (hours % 12 + minutes / 60.0f) * 30.0f * kPi / 180.0f;
  hour_angle -= kPi / 2.0f;  // Rotate to 12 o'clock position
  
  // Minute hand: 360° in 60 minutes = 6° per minute, plus second offset
  float minute_angle = (minutes + seconds / 60.0f) * 6.0f * kPi / 180.0f;
  minute_angle -= kPi / 2.0f;
  
  // Second hand supports both smooth sweep and legacy 1 Hz ticking.
  float second_position_sec = static_cast<float>(seconds);
  if (radar::clockSecondHandSweepEnabled()) {
    if (timeSync_isSynced()) {
      const uint64_t utc_ms = timeSync_getUnixTimeMs();
      const time_t local_sec =
          tzCalc_getLocalTimeFromCache(static_cast<time_t>(utc_ms / 1000ULL));
      const int second_of_minute =
          static_cast<int>((local_sec % 60 + 60) % 60);
      const float subsecond = static_cast<float>(utc_ms % 1000ULL) / 1000.0f;
      second_position_sec = static_cast<float>(second_of_minute) + subsecond;
    } else {
      // Unsynced fallback: still sweep smoothly around the dial.
      second_position_sec =
          static_cast<float>(millis() % 60000UL) / 1000.0f;
    }
  } else {
    // Keep step behavior explicit (and preserve tickSecond usage) for rollback.
    second_position_sec += tickSecond ? 0.0f : 0.0f;
  }
  float second_angle = second_position_sec * 6.0f * kPi / 180.0f;
  second_angle -= kPi / 2.0f;
  
  // Draw hour hand (short, thick)
  int hour_len = ((radius * 4) / 10) + 10;
  int hour_x = cx + static_cast<int>(cosf(hour_angle) * hour_len);
  int hour_y = cy + static_cast<int>(sinf(hour_angle) * hour_len);
  s_draw->drawWideLine(cx, cy, hour_x, hour_y, 8.5f, radar::kColorLabel);
  
  // Draw minute hand (medium, thinner)
  int minute_len = ((radius * 6) / 10) + 10;
  int minute_x = cx + static_cast<int>(cosf(minute_angle) * minute_len);
  int minute_y = cy + static_cast<int>(sinf(minute_angle) * minute_len);
  s_draw->drawWideLine(cx, cy, minute_x, minute_y, 6.0f, radar::kColorLabel);
  
  // Draw second hand (long, thin, red)
  uint16_t second_color = tft.color565(255, 0, 0);  // Red for second hand
  int second_len = (radius * 8) / 10;
  int second_x = cx + static_cast<int>(cosf(second_angle) * second_len);
  int second_y = cy + static_cast<int>(sinf(second_angle) * second_len);
  s_draw->drawWideLine(cx, cy, second_x, second_y, 3.0f, second_color);

  // Draw alarm indicator hand if alarm is enabled
  if (radar::alarmEnabled()) {
    const char* alarm_time_str = radar::alarmTime();
    // Parse alarm time (HH:MM format)
    int alarm_hours = 0, alarm_minutes = 0;
    if (alarm_time_str && strlen(alarm_time_str) >= 5) {
      sscanf(alarm_time_str, "%d:%d", &alarm_hours, &alarm_minutes);
    }
    float alarm_angle = (alarm_hours % 12 + alarm_minutes / 60.0f) * 30.0f * kPi / 180.0f;
    alarm_angle -= kPi / 2.0f;  // Rotate to 12 o'clock position
  }

  drawCenterDot(cx, cy);

  // Show current aircraft count while clock is visible (only when non-zero).
  // Draw alarm hand on top of all other elements if alarm is enabled
  if (radar::alarmEnabled()) {
    const char* alarm_time_str = radar::alarmTime();
    int alarm_hours = 0, alarm_minutes = 0;
    if (alarm_time_str && strlen(alarm_time_str) >= 5) {
      sscanf(alarm_time_str, "%d:%d", &alarm_hours, &alarm_minutes);
    }
    float alarm_angle = (alarm_hours % 12 + alarm_minutes / 60.0f) * 30.0f * kPi / 180.0f;
    alarm_angle -= kPi / 2.0f;  // Rotate to 12 o'clock position
    
    const uint16_t alarm_outline_color = tft.color565(0, 0, 0);
    uint16_t alarm_color = tft.color565(255, 165, 0);  // Orange
    int alarm_len = ((radius * 3) / 10) + 5;
    int alarm_x = cx + static_cast<int>(cosf(alarm_angle) * alarm_len);
    int alarm_y = cy + static_cast<int>(sinf(alarm_angle) * alarm_len);
    s_draw->drawWideLine(cx, cy, alarm_x, alarm_y, 4.5f, alarm_outline_color);
    s_draw->drawWideLine(cx, cy, alarm_x, alarm_y, 2.5f, alarm_color);
  }

  if (aircraft_count > 0) {
    applyClockAircraftCountStyle();
    s_draw->setTextColor(radar::kColorLabel, radar::kColorBackground);
    s_draw->setTextDatum(textdatum_t::middle_center);
    char count_label[16];
    snprintf(count_label, sizeof(count_label), "AC: %u",
             static_cast<unsigned>(aircraft_count));

    const int label_w = s_draw->textWidth(count_label);
    const int label_h = s_draw->fontHeight();
    const float label_r = 0.5f * sqrtf(static_cast<float>(label_w * label_w +
                                                           label_h * label_h));
    const int marker_radius = radius - 24;
    const float digit_clearance = label_r + (label_h * 0.9f);
    const float hand_clearance = label_r + std::max(6.0f, label_h * 0.55f);

    auto minDistanceToClockDigits = [&](int lx, int ly) -> float {
      float best = 1e9f;
      for (int i = 1; i <= 12; ++i) {
        const float da = (i - 3) * kPi / 6.0f;
        const int dx = cx + static_cast<int>(cosf(da) * marker_radius);
        const int dy = cy + static_cast<int>(sinf(da) * marker_radius);
        const float ddx = static_cast<float>(lx - dx);
        const float ddy = static_cast<float>(ly - dy);
        const float d = sqrtf(ddx * ddx + ddy * ddy);
        if (d < best) {
          best = d;
        }
      }
      return best;
    };

    // Search a dense set of angular positions/radii so AC label stays clear
    // of hands and digits instead of falling back near the bottom center.
    constexpr float kOrbitScales[] = {0.50f, 0.58f, 0.66f};
    int best_x = cx;
    int best_y = cy;
    float best_score = -1.0f;
    bool found_strict = false;

    int relaxed_x = cx;
    int relaxed_y = cy;
    float relaxed_score = -1.0f;

    for (float orbit_scale : kOrbitScales) {
      const float orbit_r = radius * orbit_scale;
      for (int deg = 0; deg < 360; deg += 8) {
        const float a = static_cast<float>(deg) * kPi / 180.0f;
        const int lx = cx + static_cast<int>(cosf(a) * orbit_r);
        const int ly = cy + static_cast<int>(sinf(a) * orbit_r);

        // Ensure label box stays inside the dial area.
        const float edge_dist = sqrtf(static_cast<float>((lx - cx) * (lx - cx) +
                                                          (ly - cy) * (ly - cy)));
        if (edge_dist + label_r > static_cast<float>(radius - 4)) {
          continue;
        }

        const float d_digits = minDistanceToClockDigits(lx, ly);
        const float d_hour = pointToSegmentDistance(static_cast<float>(lx),
                                                    static_cast<float>(ly),
                                                    static_cast<float>(cx),
                                                    static_cast<float>(cy),
                                                    static_cast<float>(hour_x),
                                                    static_cast<float>(hour_y));
        const float d_min = pointToSegmentDistance(static_cast<float>(lx),
                                                   static_cast<float>(ly),
                                                   static_cast<float>(cx),
                                                   static_cast<float>(cy),
                                                   static_cast<float>(minute_x),
                                                   static_cast<float>(minute_y));
        const float d_hands = d_hour < d_min ? d_hour : d_min;
        const float score = d_hands < d_digits ? d_hands : d_digits;

        // Keep a relaxed best candidate in case strict thresholds cannot be met.
        if (score > relaxed_score) {
          relaxed_score = score;
          relaxed_x = lx;
          relaxed_y = ly;
        }

        if (d_digits < digit_clearance || d_hands < hand_clearance) {
          continue;
        }

        if (score > best_score) {
          best_score = score;
          best_x = lx;
          best_y = ly;
          found_strict = true;
        }
      }
    }

    if (!found_strict && relaxed_score >= 0.0f) {
      best_x = relaxed_x;
      best_y = relaxed_y;
      best_score = relaxed_score;
    }

    // Hysteresis: keep previous position unless a new one is significantly better.
    if (s_clock_ac_has_last_pos) {
      const float last_d_hour = pointToSegmentDistance(
          static_cast<float>(s_clock_ac_last_x), static_cast<float>(s_clock_ac_last_y),
          static_cast<float>(cx), static_cast<float>(cy), static_cast<float>(hour_x),
          static_cast<float>(hour_y));
      const float last_d_min = pointToSegmentDistance(
          static_cast<float>(s_clock_ac_last_x), static_cast<float>(s_clock_ac_last_y),
          static_cast<float>(cx), static_cast<float>(cy), static_cast<float>(minute_x),
          static_cast<float>(minute_y));
      const float last_d_hands = last_d_hour < last_d_min ? last_d_hour : last_d_min;
      const float last_d_digits =
          minDistanceToClockDigits(s_clock_ac_last_x, s_clock_ac_last_y);
      const float last_score =
          last_d_hands < last_d_digits ? last_d_hands : last_d_digits;

      constexpr float kSwitchImprovePx = 10.0f;
      if (best_score < (last_score + kSwitchImprovePx)) {
        best_x = s_clock_ac_last_x;
        best_y = s_clock_ac_last_y;
      }
    }

    s_clock_ac_last_x = best_x;
    s_clock_ac_last_y = best_y;
    s_clock_ac_has_last_pos = true;

    s_draw->drawString(count_label, best_x, best_y);
  } else {
    s_clock_ac_has_last_pos = false;
  }

  s_draw->setTextDatum(textdatum_t::top_left);
}

void drawFlipClockFace(int cx, int cy, time_t local_time) {
  const DrawScope scope(*s_draw);
  const struct tm* time_info = localtime(&local_time);
  if (time_info == nullptr) {
    return;
  }

  const int hour24 = time_info->tm_hour;
  const int month = time_info->tm_mon + 1;
  const int day = time_info->tm_mday;
  int hour = hour24;
  if (!radar::clockUse24HourFormat()) {
    hour = hour24 % 12;
    if (hour == 0) hour = 12;
  }
  char digits[5];
  snprintf(digits, sizeof(digits), "%02d%02d", hour, time_info->tm_min);

  static char previous[5] = "";
  static char current[5] = "";
  static time_t last_minute = static_cast<time_t>(-1);
  static unsigned long last_draw_ms = 0;
  static unsigned long flip_started_ms = 0;
  static bool flipping = false;
  static time_t last_second = static_cast<time_t>(-1);
  static unsigned long roll_started_ms = 0;
  static bool rolling = false;
  const unsigned long now = millis();
  const bool recently_drawn = now - last_draw_ms < 1000;
  const time_t minute = local_time / 60;
  if (strcmp(digits, current) != 0) {
    flipping = current[0] != '\0' && minute == last_minute + 1 &&
               recently_drawn;
    memcpy(previous, current, sizeof(previous));
    memcpy(current, digits, sizeof(current));
    flip_started_ms = now;
  }
  if (local_time != last_second) {
    rolling = last_second != static_cast<time_t>(-1) &&
              local_time == last_second + 1 && recently_drawn;
    roll_started_ms = now;
    last_second = local_time;
  }
  last_minute = minute;
  last_draw_ms = now;

  constexpr unsigned long kFlipDurationMs = 420;
  const unsigned long elapsed = now - flip_started_ms;
  if (elapsed >= kFlipDurationMs) flipping = false;
  const float progress = flipping ? static_cast<float>(elapsed) / kFlipDurationMs : 1.0f;
  const uint32_t slot_elapsed = static_cast<uint32_t>(now) - s_flip_slot_started_ms;
  if (s_flip_slot_active &&
      (radar::isAlarmActive() || slot_elapsed >= radar::kFlipSlotTotalMs)) {
    s_flip_slot_active = false;
  }
  const bool show_seconds = radar::clockSecondHandSweepEnabled();
  const int tile_w = show_seconds ? 81 : 91;
  constexpr int tile_h = 220;
  constexpr int gap = 5;
  constexpr int colon_gap = 20;
  constexpr int second_dial_w = 42;
  constexpr int second_gap = 6;
  const float digit_scale_x = show_seconds ? 3.05f : 3.35f;
  constexpr float kDigitScaleY = 5.7f;
  const int main_w = 4 * tile_w + 3 * gap + colon_gap;
  const int total_w = main_w + (show_seconds ? second_gap + second_dial_w : 0);
  const int group_left = cx - total_w / 2;
  const int main_cx = group_left + main_w / 2;
  const int first_x = group_left;
  const int top = cy - tile_h / 2;
  const uint16_t top_color = tft.color565(49, 48, 53);
  const uint16_t bottom_color = tft.color565(65, 64, 69);
  const uint32_t color = radar::flipClockColor();
  const uint8_t red = (color >> 16) & 0xff;
  const uint8_t green = (color >> 8) & 0xff;
  const uint8_t blue = color & 0xff;
  const uint8_t raw_red = config::kDisplayRgbOrder ? blue : red;
  const uint8_t raw_blue = config::kDisplayRgbOrder ? red : blue;
  const uint16_t digit_color = displayRgbColor(red, green, blue);
  const uint16_t black = tft.color565(0, 0, 0);

  static const bool digits_ready = [] {
    const size_t size = _binary_data_flip_clock_digits_bin_end -
                        _binary_data_flip_clock_digits_bin_start;
    const bool valid = radar::validateFlipDigits(
        _binary_data_flip_clock_digits_bin_start, size);
    if (!valid) {
      PR_SERIAL.println("[Clock] Invalid flip-clock digit artwork; using bitmap font");
    }
    return valid;
  }();
  uint16_t digit_colors[2][16];
  for (int half = 0; half < 2; ++half) {
    const int background_r = half == 0 ? 49 : 65;
    const int background_g = half == 0 ? 48 : 64;
    const int background_b = half == 0 ? 53 : 69;
    for (int alpha = 0; alpha < 16; ++alpha) {
      digit_colors[half][alpha] = tft.color565(
          radar::blendFlipClockChannel(raw_red, background_r, alpha),
          radar::blendFlipClockChannel(green, background_g, alpha),
          radar::blendFlipClockChannel(raw_blue, background_b, alpha));
    }
  }

  s_draw->fillScreen(black);
  displayFontSetBitmap(*s_draw, &fonts::FreeSansBold24pt7b);
  s_draw->setTextDatum(textdatum_t::baseline_center);
  s_draw->setTextColor(digit_color);
  s_draw->startWrite();
  for (int i = 0; i < 4; ++i) {
    const int x = first_x +
                  i * (tile_w + gap) +
                  (i >= 2 ? colon_gap : 0);
    s_draw->fillRoundRect(x, top, tile_w, tile_h, 6, top_color);
    s_draw->fillRect(x, cy, tile_w, tile_h / 2 - 5, bottom_color);
    s_draw->fillRoundRect(x, cy - 5, tile_w, tile_h / 2 + 5, 6, bottom_color);

    auto drawHalf = [&](char digit, bool upper, float scale) {
      if (!digits_ready || digit < '0' || digit > '9') {
        const char label[] = {digit, '\0'};
        s_draw->setClipRect(x, upper ? top : cy, tile_w, tile_h / 2);
        const float scale_y = kDigitScaleY * scale;
        s_draw->setTextSize(digit_scale_x, scale_y);
        s_draw->drawString(label, x + tile_w / 2,
                           cy + static_cast<int>(15.5f * scale_y));
        s_draw->clearClipRect();
        return;
      }

      const int glyph_w = tile_w - 8;
      const int glyph_left = x + (tile_w - glyph_w) / 2;
      const int clip_top = upper ? top : cy;
      const int clip_bottom = upper ? cy : top + tile_h;
      const uint16_t* colors = digit_colors[upper ? 0 : 1];
      radar::forEachFlipDigitRun(
          _binary_data_flip_clock_digits_bin_start, digit - '0',
          [&](int run_x, int run_y, int length, uint8_t alpha) {
            const int y0 = std::max(
                clip_top, cy + static_cast<int>(floorf(
                                   (run_y - radar::kFlipDigitHeight / 2) * scale)));
            const int y1 = std::min(
                clip_bottom, cy + static_cast<int>(floorf(
                                      (run_y + 1 - radar::kFlipDigitHeight / 2) *
                                      scale)));
            if (y1 <= y0) return;
            const int x0 = glyph_left + run_x * glyph_w / radar::kFlipDigitWidth;
            const int x1 = glyph_left +
                           (run_x + length) * glyph_w / radar::kFlipDigitWidth;
            if (x1 > x0) s_draw->fillRect(x0, y0, x1 - x0, y1 - y0, colors[alpha]);
          });
    };

    const bool changed = flipping && previous[i] != current[i];
    const auto slot = radar::flipClockSlotFrame(
        s_flip_slot_active ? slot_elapsed : radar::kFlipSlotTotalMs, i,
        static_cast<uint8_t>(current[i] - '0'));
    if (slot.rolling) {
      auto drawRollingDigit = [&](uint8_t digit, int shift_y) {
        if (!digits_ready) {
          const char label[] = {static_cast<char>('0' + digit), '\0'};
          s_draw->setClipRect(x, top + 2, tile_w, tile_h - 4);
          s_draw->setTextSize(digit_scale_x, kDigitScaleY);
          s_draw->drawString(label, x + tile_w / 2,
                             cy + static_cast<int>(15.5f * kDigitScaleY) + shift_y);
          s_draw->clearClipRect();
          return;
        }
        const int glyph_w = tile_w - 8;
        const int glyph_left = x + (tile_w - glyph_w) / 2;
        radar::forEachFlipDigitRun(
            _binary_data_flip_clock_digits_bin_start, digit,
            [&](int run_x, int run_y, int length, uint8_t alpha) {
              const int y = cy - radar::kFlipDigitHeight / 2 + run_y + shift_y;
              if (y < top + 2 || y >= top + tile_h - 2) return;
              const int x0 = glyph_left + run_x * glyph_w / radar::kFlipDigitWidth;
              const int x1 = glyph_left +
                             (run_x + length) * glyph_w / radar::kFlipDigitWidth;
              if (x1 > x0) {
                s_draw->fillRect(x0, y, x1 - x0, 1,
                                 digit_colors[y < cy ? 0 : 1][alpha]);
              }
            });
      };
      const int offset = static_cast<int>(slot.offset * tile_h);
      drawRollingDigit(slot.digit, offset);
      drawRollingDigit(slot.next_digit, offset - tile_h);
    } else {
      drawHalf(current[i], true, 1.0f);
      drawHalf(changed ? previous[i] : current[i], false, 1.0f);
      if (changed && progress < 0.5f) {
        const float scale = 1.0f - progress * 2.0f;
        const int flap_h = static_cast<int>((tile_h / 2) * scale);
        s_draw->fillRect(x, cy - flap_h, tile_w, flap_h, top_color);
        if (flap_h > 0) drawHalf(previous[i], true, scale);
      } else if (changed) {
        const float scale = progress * 2.0f - 1.0f;
        const int flap_h = static_cast<int>((tile_h / 2) * scale);
        s_draw->fillRect(x, cy, tile_w, flap_h, bottom_color);
        if (flap_h > 0) drawHalf(current[i], false, scale);
      }
    }
    s_draw->drawFastHLine(x, cy, tile_w, black);
  }
  s_draw->endWrite();
  s_draw->setTextDatum(textdatum_t::middle_center);
  if ((time_info->tm_sec % 2) == 0) {
    s_draw->fillCircle(main_cx, cy - 40, 9, digit_color);
    s_draw->fillCircle(main_cx, cy + 40, 9, digit_color);
  }

  if (show_seconds) {
    constexpr int second_step = 12;
    constexpr unsigned long kRollDurationMs = 350;
    const int second_x = group_left + main_w + second_gap;
    const int second_value = time_info->tm_sec;
    const unsigned long roll_elapsed = now - roll_started_ms;
    const bool animate_seconds = rolling && roll_elapsed < kRollDurationMs;
    const int offset = animate_seconds
                           ? second_step - static_cast<int>(second_step * roll_elapsed /
                                                            kRollDurationMs)
                           : 0;
    s_draw->fillRoundRect(second_x, top, second_dial_w, tile_h, 6, bottom_color);
    s_draw->drawRoundRect(second_x, top, second_dial_w, tile_h, 6, top_color);
    s_draw->setClipRect(second_x + 1, top + 1, second_dial_w - 2, tile_h - 2);
    displayFontSetBitmap(*s_draw, &fonts::FreeSansBold12pt7b);
    s_draw->setTextSize(1);
    s_draw->setTextColor(digit_color);
    const int visible_steps = tile_h / (2 * second_step) + 2;
    for (int relative = -visible_steps; relative <= visible_steps; ++relative) {
      const int value = (second_value + relative + 60) % 60;
      const int y = cy - relative * second_step - offset;
      if (value % 10 == 0) {
        char label[3];
        snprintf(label, sizeof(label), "%02d", value);
        s_draw->drawString(label, second_x + second_dial_w / 2, y);
      } else {
        s_draw->fillCircle(second_x + second_dial_w / 2, y, 2, digit_color);
      }
    }
    s_draw->clearClipRect();
    s_draw->drawFastHLine(second_x + 2, cy, 5, digit_color);
    s_draw->drawFastHLine(second_x + second_dial_w - 7, cy, 5, digit_color);
  }
  if (radar::alarmEnabled()) {
    char alarm_time[20];
    formatHhMmLabel(radar::alarmTime(), radar::clockUse24HourFormat(),
                    alarm_time, sizeof(alarm_time));
    char alarm_label[32];
    snprintf(alarm_label, sizeof(alarm_label), "ALARM %s",
             alarm_time[0] != '\0' ? alarm_time : "--");
    displayFontSetBitmap(*s_draw, &fonts::FreeSansBold12pt7b);
    s_draw->setTextSize(1);
    s_draw->setTextColor(tft.color565(255, 170, 60), black);
    s_draw->drawString(alarm_label, cx, top - 32);
  }
  if (!radar::isAlarmActive()) {
    constexpr int date_tile_w = 30;
    constexpr int date_tile_h = 52;
    constexpr int date_gap = 4;
    constexpr int slash_gap = 16;
    constexpr int date_width = 4 * date_tile_w + 3 * date_gap + slash_gap;
    constexpr int glyph_w = 18;
    constexpr int glyph_h = 44;
    const int date_left = cx - date_width / 2;
    const int date_top = top + tile_h + 10;
    const int date_mid = date_top + date_tile_h / 2;
    char date_digits[4];
    radar::flipClockDateDigits(month, day, date_digits);

    displayFontSetBitmap(*s_draw, &fonts::FreeSansBold18pt7b);
    s_draw->setTextDatum(textdatum_t::middle_center);
    s_draw->setTextColor(digit_color);
    s_draw->startWrite();
    for (int i = 0; i < 4; ++i) {
      const int x = date_left + i * (date_tile_w + date_gap) +
                    (i >= 2 ? slash_gap : 0);
      s_draw->fillRoundRect(x, date_top, date_tile_w, date_tile_h, 4, top_color);
      s_draw->fillRect(x, date_mid, date_tile_w, date_tile_h / 2 - 3, bottom_color);
      s_draw->fillRoundRect(x, date_mid - 3, date_tile_w,
                            date_tile_h / 2 + 3, 4, bottom_color);

      const char digit = date_digits[i];
      if (digit != ' ') {
        if (digits_ready) {
          const int glyph_left = x + (date_tile_w - glyph_w) / 2;
          const int glyph_top = date_top + (date_tile_h - glyph_h) / 2;
          radar::forEachScaledFlipDigitRun(
              _binary_data_flip_clock_digits_bin_start, digit - '0', glyph_w, glyph_h,
              [&](int x0, int y0, int width, int height, uint8_t alpha) {
                const int y = glyph_top + y0;
                s_draw->fillRect(glyph_left + x0, y, width, height,
                                 digit_colors[y < date_mid ? 0 : 1][alpha]);
              });
        } else {
          const char label[] = {digit, '\0'};
          s_draw->drawString(label, x + date_tile_w / 2, date_mid);
        }
      }
      s_draw->drawFastHLine(x, date_mid, date_tile_w, black);
    }
    for (int offset = -1; offset <= 1; ++offset) {
      s_draw->drawLine(cx - 5 + offset, date_mid + 14,
                       cx + 5 + offset, date_mid - 14, digit_color);
    }
    s_draw->endWrite();
  }
  s_draw->setTextSize(1);
  s_draw->setTextDatum(textdatum_t::top_left);
}

void drawDigitalClockFace(int cx, int cy, int radius, time_t localTime,
                          size_t aircraft_count) {
  const DrawScope scope(*s_draw);
  struct tm* tm_info = localtime(&localTime);
  if (tm_info == nullptr) {
    return;
  }

  const bool is_night_now = (tm_info->tm_hour < 6 || tm_info->tm_hour >= 19);

  auto drawSimpleWeatherIcon = [&](int weather_code, int icon_cx, int icon_cy,
                                   int icon_r, uint16_t icon_color,
                                   bool night_variant) {
    if (weather_code >= 8000) {
      // Thunderstorm: cloud + bolt
      s_draw->fillCircle(icon_cx - 10, icon_cy, icon_r - 6, icon_color);
      s_draw->fillCircle(icon_cx + 4, icon_cy - 2, icon_r - 4, icon_color);
      s_draw->fillRoundRect(icon_cx - 16, icon_cy + 2, 34, 10, 5, icon_color);
      const uint16_t bolt = tft.color565(255, 210, 70);
      s_draw->fillTriangle(icon_cx - 2, icon_cy + 6, icon_cx + 8, icon_cy + 6,
                           icon_cx - 3, icon_cy + 24, bolt);
      s_draw->fillTriangle(icon_cx - 5, icon_cy + 15, icon_cx + 2, icon_cy + 15,
                           icon_cx - 9, icon_cy + 30, bolt);
      return;
    }

    if (weather_code >= 5000 || weather_code == 6001 || weather_code == 6000) {
      // Snow/freeze.
      s_draw->fillCircle(icon_cx - 10, icon_cy, icon_r - 6, icon_color);
      s_draw->fillCircle(icon_cx + 4, icon_cy - 2, icon_r - 4, icon_color);
      s_draw->fillRoundRect(icon_cx - 16, icon_cy + 2, 34, 10, 5, icon_color);
      const uint16_t snow = tft.color565(170, 220, 255);
      s_draw->fillCircle(icon_cx - 10, icon_cy + 20, 2, snow);
      s_draw->fillCircle(icon_cx, icon_cy + 24, 2, snow);
      s_draw->fillCircle(icon_cx + 10, icon_cy + 20, 2, snow);
      return;
    }

    if (weather_code >= 4000 && weather_code <= 4201) {
      // Rain.
      s_draw->fillCircle(icon_cx - 10, icon_cy, icon_r - 6, icon_color);
      s_draw->fillCircle(icon_cx + 4, icon_cy - 2, icon_r - 4, icon_color);
      s_draw->fillRoundRect(icon_cx - 16, icon_cy + 2, 34, 10, 5, icon_color);
      const uint16_t rain = tft.color565(90, 185, 255);
      s_draw->fillCircle(icon_cx - 8, icon_cy + 21, 2, rain);
      s_draw->fillCircle(icon_cx + 2, icon_cy + 24, 2, rain);
      s_draw->fillCircle(icon_cx + 12, icon_cy + 21, 2, rain);
      return;
    }

    if (weather_code == 1000 || weather_code == 1100) {
      // Clear sky: sun by day, moon by night.
      if (night_variant) {
        const uint16_t moon = tft.color565(190, 140, 255);
        s_draw->fillCircle(icon_cx, icon_cy, icon_r - 6, moon);
        s_draw->fillCircle(icon_cx + 8, icon_cy - 5, icon_r - 8, radar::kColorBackground);
        return;
      }
      const uint16_t sun = tft.color565(255, 210, 70);
      s_draw->fillCircle(icon_cx, icon_cy, icon_r - 6, sun);
      for (int i = 0; i < 8; ++i) {
        const float ang = (static_cast<float>(i) * 45.0f) * 3.14159265f / 180.0f;
        const int x0 = icon_cx + static_cast<int>(cosf(ang) * (icon_r - 1));
        const int y0 = icon_cy + static_cast<int>(sinf(ang) * (icon_r - 1));
        const int x1 = icon_cx + static_cast<int>(cosf(ang) * (icon_r + 8));
        const int y1 = icon_cy + static_cast<int>(sinf(ang) * (icon_r + 8));
        s_draw->drawWideLine(x0, y0, x1, y1, 1.0f, sun);
      }
      return;
    }

    if (weather_code == 1101) {
      // Partly cloudy.
      if (night_variant) {
        const uint16_t moon = tft.color565(190, 140, 255);
        s_draw->fillCircle(icon_cx - 10, icon_cy - 8, icon_r - 10, moon);
        s_draw->fillCircle(icon_cx - 4, icon_cy - 11, icon_r - 12, radar::kColorBackground);
      } else {
        const uint16_t sun = tft.color565(255, 210, 70);
        s_draw->fillCircle(icon_cx - 10, icon_cy - 8, icon_r - 10, sun);
        for (int i = 0; i < 8; ++i) {
          const float ang = (static_cast<float>(i) * 45.0f) * 3.14159265f / 180.0f;
          const int x0 = icon_cx - 10 + static_cast<int>(cosf(ang) * (icon_r - 6));
          const int y0 = icon_cy - 8 + static_cast<int>(sinf(ang) * (icon_r - 6));
          const int x1 = icon_cx - 10 + static_cast<int>(cosf(ang) * (icon_r));
          const int y1 = icon_cy - 8 + static_cast<int>(sinf(ang) * (icon_r));
          s_draw->drawWideLine(x0, y0, x1, y1, 1.0f, sun);
        }
      }
      s_draw->fillCircle(icon_cx - 6, icon_cy, icon_r - 7, icon_color);
      s_draw->fillCircle(icon_cx + 8, icon_cy - 2, icon_r - 5, icon_color);
      s_draw->fillRoundRect(icon_cx - 20, icon_cy + 2, 40, 12, 6, icon_color);
      return;
    }

    // Default: cloud.
    s_draw->fillCircle(icon_cx - 10, icon_cy, icon_r - 6, icon_color);
    s_draw->fillCircle(icon_cx + 4, icon_cy - 2, icon_r - 4, icon_color);
    s_draw->fillRoundRect(icon_cx - 16, icon_cy + 2, 34, 10, 5, icon_color);
  };

  auto formatEpochTimeLabel = [&](int64_t epoch, bool use_24h, char* out, size_t out_len) {
    if (out == nullptr || out_len == 0) {
      return;
    }
    out[0] = '\0';
    if (epoch <= 0) {
      return;
    }
    const time_t tt_local =
      tzCalc_getLocalTimeFromCache(static_cast<time_t>(epoch));
    struct tm* t = localtime(&tt_local);
    if (t == nullptr) {
      return;
    }
    if (use_24h) {
      snprintf(out, out_len, "%02d:%02d", t->tm_hour, t->tm_min);
    } else {
      int h = t->tm_hour % 12;
      if (h == 0) {
        h = 12;
      }
      snprintf(out, out_len, "%d:%02d %s", h, t->tm_min,
               (t->tm_hour >= 12) ? "PM" : "AM");
    }
  };

  auto drawSunriseIcon = [&](int x, int y) {
    const uint16_t sun = tft.color565(255, 216, 92);
    const uint16_t accent = tft.color565(120, 205, 255);
    s_draw->drawLine(x - 14, y + 3, x + 14, y + 3, sun);  // horizon
    s_draw->fillCircle(x, y - 1, 7, sun);                  // sun disk
    s_draw->fillRect(x - 14, y + 4, 29, 8, radar::kColorBackground);  // mask lower half
    s_draw->drawLine(x, y - 16, x, y - 9, accent);         // up arrow shaft
    s_draw->drawLine(x, y - 16, x - 3, y - 13, accent);    // up arrow head
    s_draw->drawLine(x, y - 16, x + 3, y - 13, accent);
  };

  auto drawSunsetIcon = [&](int x, int y) {
    const uint16_t sun = tft.color565(255, 150, 82);
    const uint16_t accent = tft.color565(255, 120, 95);
    s_draw->drawLine(x - 14, y + 3, x + 14, y + 3, sun);  // horizon
    s_draw->fillCircle(x, y - 1, 7, sun);                  // sun disk
    s_draw->fillRect(x - 14, y + 4, 29, 8, radar::kColorBackground);  // mask lower half
    s_draw->drawLine(x, y - 9, x, y - 2, accent);          // down arrow shaft
    s_draw->drawLine(x, y - 2, x - 3, y - 5, accent);      // down arrow head
    s_draw->drawLine(x, y - 2, x + 3, y - 5, accent);
  };

  const bool use_24_hour = radar::clockUse24HourFormat();
  const bool can_show_forecast = services::weather::hasForecast();
  if (!can_show_forecast) {
    s_clock_weather_page = ClockWeatherPage::kNow;
  }

  if (s_clock_weather_page == ClockWeatherPage::kForecast && can_show_forecast) {
    const services::weather::ForecastData& wx = services::weather::forecast();

    displayFontSetBitmap(*s_draw, &fonts::FreeSansBold24pt7b);
    s_draw->setTextColor(radar::kColorLabel, radar::kColorBackground);
    s_draw->setTextDatum(textdatum_t::middle_center);
    s_draw->drawString("Forecast", cx, cy - 170);

    const int col_spacing = 138;
    const int first_x = cx - col_spacing;
    const int row_day_y = cy - 128;
    const int row_icon_y = cy - 88;
    const int row_high_y = cy - 28;
    const int row_low_y = cy + 8;
    const int row_rain_y = cy + 40;

    const int card_w = 120;
    const int card_h = 188;
    const int card_top = cy - 150;
    const uint16_t card_bg = tft.color565(10, 18, 34);
    const uint16_t card_border = tft.color565(32, 54, 84);

    for (int i = 0; i < services::weather::kForecastDays; ++i) {
      const int col_x = first_x + (i * col_spacing);
      const services::weather::DayForecast& day = wx.days[i];

      s_draw->fillRoundRect(col_x - (card_w / 2), card_top, card_w, card_h, 14, card_bg);
      s_draw->drawRoundRect(col_x - (card_w / 2), card_top, card_w, card_h, 14, card_border);

      char day_label[12] = "--";
      if (i == 0) {
        strlcpy(day_label, "Today", sizeof(day_label));
      } else if (day.valid && day.date_epoch > 0) {
        const time_t day_tt_local =
            tzCalc_getLocalTimeFromCache(static_cast<time_t>(day.date_epoch));
        struct tm* day_tm = localtime(&day_tt_local);
        if (day_tm != nullptr) {
          strftime(day_label, sizeof(day_label), "%a", day_tm);
        }
      }

      displayFontSetBitmap(*s_draw, &fonts::FreeSansBold12pt7b);
      s_draw->setTextColor(i == 0 ? tft.color565(60, 220, 120) : radar::kColorLabel,
                           radar::kColorBackground);
      s_draw->setTextDatum(textdatum_t::middle_center);
      s_draw->drawString(day_label, col_x, row_day_y);

      drawSimpleWeatherIcon(day.valid ? day.weather_code : 1001, col_x, row_icon_y, 24,
                tft.color565(230, 240, 255), false);

      const char* unit = services::weather::temperatureUnitCode();
      char hi_buf[16];
      char lo_buf[16];
      if (day.valid) {
        snprintf(hi_buf, sizeof(hi_buf), "%d%s", static_cast<int>(lroundf(day.temp_max)), unit);
        snprintf(lo_buf, sizeof(lo_buf), "%d%s", static_cast<int>(lroundf(day.temp_min)), unit);
      } else {
        strlcpy(hi_buf, "--", sizeof(hi_buf));
        strlcpy(lo_buf, "--", sizeof(lo_buf));
      }

      displayFontSetBitmap(*s_draw, &fonts::FreeSansBold24pt7b);
      s_draw->setTextColor(radar::kColorLabel, radar::kColorBackground);
      s_draw->drawString(hi_buf, col_x, row_high_y);

      displayFontSetBitmap(*s_draw, &fonts::FreeSansBold12pt7b);
      s_draw->setTextColor(tft.color565(150, 185, 220), radar::kColorBackground);
      s_draw->drawString(lo_buf, col_x, row_low_y);

      char rain_buf[20];
      if (day.valid && day.precip_probability >= 0) {
        const int pct = std::max(0, std::min(100, day.precip_probability));
        snprintf(rain_buf, sizeof(rain_buf), "Rain %d%%", pct);
      } else {
        strlcpy(rain_buf, "Rain --", sizeof(rain_buf));
      }
      s_draw->setTextColor(tft.color565(120, 200, 255), radar::kColorBackground);
      s_draw->drawString(rain_buf, col_x, row_rain_y);
    }

    displayFontSetBitmap(*s_draw, &fonts::FreeSansBold9pt7b);
    s_draw->setTextColor(tft.color565(120, 130, 150), radar::kColorBackground);
    s_draw->drawString("tap clock to return", cx, cy + radius - 24);

    s_draw->setTextDatum(textdatum_t::top_left);
    return;
  }

  // Current weather clock page, styled to mirror the reference display.
  const int hour24 = tm_info->tm_hour;
  int hours = hour24;
  if (!use_24_hour) {
    hours %= 12;
    if (hours == 0) {
      hours = 12;
    }
  }

  char time_buf[16];
  if (use_24_hour) {
    snprintf(time_buf, sizeof(time_buf), "%02d:%02d", hours, tm_info->tm_min);
  } else {
    snprintf(time_buf, sizeof(time_buf), "%d:%02d%s", hours, tm_info->tm_min,
             (hour24 >= 12) ? "PM" : "AM");
  }

  char date_buf[32];
  strftime(date_buf, sizeof(date_buf), "%a, %b %d", tm_info);

  displayFontSetBitmap(*s_draw, &fonts::FreeSansBold24pt7b);
  s_draw->setTextDatum(textdatum_t::middle_center);
  s_draw->setTextColor(tft.color565(65, 230, 135), radar::kColorBackground);
  s_draw->setTextSize(1.3f);
  s_draw->drawString(time_buf, cx, cy - 140);
  s_draw->setTextSize(1);

  displayFontSetBitmap(*s_draw, &fonts::FreeSansBold18pt7b);
  s_draw->setTextColor(radar::kColorLabel, radar::kColorBackground);
  s_draw->drawString(date_buf, cx, cy - 80);

  const char* temp_label = services::weather::temperatureLabel();
  const bool has_temp = temp_label != nullptr && temp_label[0] != '\0';
  const int weather_row_y = cy - 20;

  const uint16_t panel_bg = tft.color565(10, 18, 34);
  const uint16_t panel_border = tft.color565(32, 54, 84);
  s_draw->fillRoundRect(cx - 140, cy - 52, 280, 78, 16, panel_bg);
  s_draw->drawRoundRect(cx - 140, cy - 52, 280, 78, 16, panel_border);

  if (can_show_forecast) {
    drawSimpleWeatherIcon(services::weather::forecast().current_weather_code,
                          cx - 56, weather_row_y - 4, 24,
                          tft.color565(230, 240, 255), is_night_now);
  }

  displayFontSetBitmap(*s_draw, &fonts::FreeSansBold24pt7b);
  s_draw->setTextColor(radar::kColorLabel, radar::kColorBackground);
  s_draw->setTextDatum(textdatum_t::middle_left);
  s_draw->drawString(has_temp ? temp_label : "--", cx - 20, weather_row_y);

  if (can_show_forecast) {
    char rise_buf[20];
    char set_buf[20];
    formatEpochTimeLabel(services::weather::forecast().sunrise_epoch, use_24_hour,
                         rise_buf, sizeof(rise_buf));
    formatEpochTimeLabel(services::weather::forecast().sunset_epoch, use_24_hour,
                         set_buf, sizeof(set_buf));

    displayFontSetBitmap(*s_draw, &fonts::FreeSansBold12pt7b);
    s_draw->setTextDatum(textdatum_t::middle_left);

    const int base_y = cy + 74;
    const int left_x = cx - 120;
    const int right_x = cx + 44;
    const int icon_text_gap = 20;

    drawSunriseIcon(left_x, base_y - 2);
    s_draw->setTextColor(tft.color565(150, 185, 220), radar::kColorBackground);
    s_draw->drawString((rise_buf[0] != '\0') ? rise_buf : "--", left_x + icon_text_gap, base_y);

    drawSunsetIcon(right_x, base_y - 2);
    s_draw->setTextColor(tft.color565(150, 185, 220), radar::kColorBackground);
    s_draw->drawString((set_buf[0] != '\0') ? set_buf : "--", right_x + icon_text_gap, base_y);
  }

  {
    const bool show_alarm = radar::alarmEnabled();
    const bool show_night = radar::nightModeEnabled();
    if (show_alarm || show_night) {
      displayFontSetBitmap(*s_draw, &fonts::FreeSansBold12pt7b);
      s_draw->setTextDatum(textdatum_t::middle_center);
      int row_y = cy + 108;

      if (show_alarm) {
        char alarm_buf[20];
        formatHhMmLabel(radar::alarmTime(), use_24_hour, alarm_buf, sizeof(alarm_buf));
        char alarm_label[32];
        snprintf(alarm_label, sizeof(alarm_label), "ALARM %s",
                 alarm_buf[0] != '\0' ? alarm_buf : "--");
        s_draw->setTextColor(tft.color565(255, 170, 60), radar::kColorBackground);
        s_draw->drawString(alarm_label, cx, row_y);
        row_y += 34;
      }

      if (show_night) {
        char start_buf[20];
        char end_buf[20];
        formatHhMmLabel(radar::nightModeStart(), use_24_hour, start_buf, sizeof(start_buf));
        formatHhMmLabel(radar::nightModeEnd(), use_24_hour, end_buf, sizeof(end_buf));
        char night_label[40];
        snprintf(night_label, sizeof(night_label), "NIGHT %s-%s",
                 start_buf[0] != '\0' ? start_buf : "--",
                 end_buf[0] != '\0' ? end_buf : "--");
        s_draw->setTextColor(tft.color565(140, 170, 230), radar::kColorBackground);
        s_draw->drawString(night_label, cx, row_y);
        row_y += 34;
      }

      s_draw->setTextDatum(textdatum_t::middle_left);
    }
  }

  if (aircraft_count > 0) {
    displayFontSetBitmap(*s_draw, &fonts::FreeSansBold9pt7b);
    s_draw->setTextDatum(textdatum_t::middle_center);
    s_draw->setTextColor(tft.color565(135, 145, 165), radar::kColorBackground);
    char count_label[16];
    snprintf(count_label, sizeof(count_label), "AC:%u", static_cast<unsigned>(aircraft_count));
    s_draw->drawString(count_label, cx, cy + radius - 28);
  }

  if (can_show_forecast) {
    displayFontSetBitmap(*s_draw, &fonts::FreeSansBold9pt7b);
    s_draw->setTextDatum(textdatum_t::middle_center);
    s_draw->setTextColor(tft.color565(120, 130, 150), radar::kColorBackground);
    s_draw->drawString("tap for forecast", cx, cy + radius - 14);
  }

  s_draw->setTextDatum(textdatum_t::top_left);
}

template <typename Gfx>
void drawDigitalClockBackgroundFace(Gfx& gfx) {
  gfx.fillScreen(radar::kColorBackground);
}

template <typename Gfx>
void drawStaticGrid(Gfx& gfx) {
  initLabelMetrics();
  const DrawScope scope(gfx);
  displayFontEnsureLoaded(gfx);
  const int cx = radar::kCenterX;
  const int cy = radar::kCenterY;
  const int grid_r = radar::kGridOuterRadius;

  gfx.fillScreen(radar::kColorBackground);

  drawRings(cx, cy, grid_r);
  drawCrosshairs(cx, cy, grid_r, radar::kColorGrid);
  drawHourTicks(cx, cy, grid_r);
  initPalette();
  runway::LabelRect center_label{};
  const bool has_center_label = locationLabelBounds(cx, cy, &center_label);
  runway::drawLargeAirportRunways(gfx, has_center_label ? &center_label : nullptr);
  drawCenterDot(cx, cy);
  drawLocationLabel(cx, cy);
  drawCardinalLabels();
  drawScaleLabel(cx, cy, grid_r);
  gfx.setTextDatum(textdatum_t::top_left);
}

int distSqBetween(int ax, int ay, int bx, int by) {
  const int dx = ax - bx;
  const int dy = ay - by;
  return dx * dx + dy * dy;
}

bool pointInRect(int x, int y, int left, int top, int right, int bottom) {
  return x >= left && x <= right && y >= top && y <= bottom;
}

void aircraftTagBounds(const services::adsb::Aircraft& plane, int x, int y,
                       int* left, int* top, int* right, int* bottom) {
  initTagLabelMetrics();
  const DrawScope scope(tft);
  applyTagStyle();

  const int line_h = s_draw->fontHeight();
  const int block_w = measureTagBlockWidth(plane);
  const int block_h = line_h * 3;
  int ly = y - block_h / 2;

  const int symbol_half =
      radar::kAircraftNoseLenPx + radar::kAircraftTailHalfPx;
  const bool tag_on_right = x < radar::kCenterX;
  int anchor_x = 0;
  if (tag_on_right) {
    anchor_x = x + symbol_half + radar::kAircraftLabelGapPx;
    anchor_x = std::min(anchor_x, radar::kSize - block_w - 1);
    *left = anchor_x;
    *right = anchor_x + block_w;
  } else {
    anchor_x = x - symbol_half - radar::kAircraftLabelGapPx;
    anchor_x = std::max(anchor_x, block_w + 1);
    *left = anchor_x - block_w;
    *right = anchor_x;
  }
  ly = std::max(1, std::min(ly, radar::kSize - block_h - 1));
  *top = ly;
  *bottom = ly + block_h;
}

bool pointForAircraft(const services::adsb::Aircraft& plane, int* out_x,
                      int* out_y, bool* out_beyond_dot) {
  float dx_km = 0.0f;
  float dy_km = 0.0f;
  float dist_km = 0.0f;
  offsetKmFromCenter(plane.lat, plane.lon, &dx_km, &dy_km, &dist_km);

  if (isInsideOuterRingKm(dist_km)) {
    latLonToScreen(plane.lat, plane.lon, out_x, out_y);
    *out_beyond_dot = false;
    return true;
  }

  if (beyondRingEdgeDotFromLatLon(plane.lat, plane.lon, out_x, out_y)) {
    *out_beyond_dot = true;
    return true;
  }

  return false;
}

bool findAircraftAtPoint(int x, int y, services::adsb::Aircraft* selected) {
  size_t n = 0;
  const services::adsb::Aircraft* planes = refreshAircraftSnapshot(&n);
  const float draw_max_km = radar::fetchRadiusKm();

  AircraftDrawItem items[services::adsb::kMaxAircraft];
  AircraftDrawItem emergency_items[services::adsb::kMaxAircraft];
  radar::AircraftMarkerBounds markers[services::adsb::kMaxAircraft];
  size_t draw_count = 0;
  size_t emergency_count = 0;
  size_t marker_count = 0;
  for (size_t i = 0; i < n; ++i) {
    float dx_km = 0.0f;
    float dy_km = 0.0f;
    float dist_km = 0.0f;
    offsetKmFromCenter(planes[i].lat, planes[i].lon, &dx_km, &dy_km, &dist_km);
    if (dist_km > draw_max_km) {
      continue;
    }

    int px = 0;
    int py = 0;
    if (!isInsideOuterRingKm(dist_km)) {
      if (beyondRingEdgeDotFromLatLon(planes[i].lat, planes[i].lon, &px, &py)) {
        markers[marker_count++] = {px, py,
                                   radar::kBeyondRingDotRadiusPx + radar::scalePx(3)};
      }
      continue;
    }
    latLonToScreen(planes[i].lat, planes[i].lon, &px, &py);
    const bool is_emergency = isEmergencySquawk(planes[i].squawk) ||
                              isTestEmergency(planes[i].hex);
    markers[marker_count++] = aircraftMarkerBounds(px, py, is_emergency);
    AircraftDrawItem& item = is_emergency ? emergency_items[emergency_count++] :
                                            items[draw_count++];
    item.index = i;
    item.x = px;
    item.y = py;
    item.dist_sq = distSqFromCenter(px, py);
  }

  sortDrawItemsLowAltFirst(items, draw_count, planes);
  sortDrawItemsLowAltFirst(emergency_items, emergency_count, planes);
  TagPlacement placed_tags[services::adsb::kMaxAircraft];
  size_t placed_tag_count = 0;
  {
    const DrawScope scope(tft);
    for (size_t d = 0; d < draw_count; ++d) {
      const size_t i = items[d].index;
      TagPlacement placement{};
      chooseStableTagPlacement(items[d].x, items[d].y, planes[i], i, placed_tags,
                               placed_tag_count, markers, marker_count, &placement);
      placed_tags[placed_tag_count] = placement;
      ++placed_tag_count;
    }
    optimizeTagPlacements(placed_tags, 0, placed_tag_count, planes, markers, marker_count);
    saveTagPlacementsToCache(placed_tags, placed_tag_count, planes);
    if (emergency_count > 0 && shouldBlinkEmergencyTag()) {
      const size_t first_emergency_tag = placed_tag_count;
      s_tag_scale = 1.25f;
      for (size_t d = 0; d < emergency_count; ++d) {
        const size_t i = emergency_items[d].index;
        TagPlacement placement{};
        chooseStableTagPlacement(emergency_items[d].x, emergency_items[d].y,
                                 planes[i], i, placed_tags, placed_tag_count,
                                 markers, marker_count, &placement);
        placed_tags[placed_tag_count++] = placement;
      }
      optimizeTagPlacements(placed_tags, first_emergency_tag, placed_tag_count, planes,
                            markers, marker_count);
      saveTagPlacementsToCache(placed_tags, placed_tag_count, planes);
      s_tag_scale = 1.0f;
    }
  }

  int32_t best_alt_ft = INT32_MIN;
  int best_dist_sq = 0;
  bool found = false;
  for (size_t i = 0; i < n; ++i) {
    float dx_km = 0.0f;
    float dy_km = 0.0f;
    float dist_km = 0.0f;
    offsetKmFromCenter(planes[i].lat, planes[i].lon, &dx_km, &dy_km, &dist_km);

    // Keep tap targets consistent with what is actually drawn on-screen.
    if (dist_km > draw_max_km) {
      continue;
    }

    int px = 0;
    int py = 0;
    bool beyond_dot = false;

    if (!pointForAircraft(planes[i], &px, &py, &beyond_dot)) {
      continue;
    }

    const int marker_hit_radius =
      beyond_dot ? (radar::kBeyondRingDotRadiusPx + 30) : 30;
    const int d = distSqBetween(x, y, px, py);
    bool hit = (d <= marker_hit_radius * marker_hit_radius);

    if (!hit && !beyond_dot) {
      int left = 0;
      int top = 0;
      int right = 0;
      int bottom = 0;
      bool used_cached = false;
      for (size_t t = 0; t < placed_tag_count; ++t) {
        if (placed_tags[t].plane_index != i) {
          continue;
        }
        left = placed_tags[t].left;
        top = placed_tags[t].top;
        right = placed_tags[t].right;
        bottom = placed_tags[t].bottom;
        used_cached = true;
        break;
      }
      if (!used_cached) {
        aircraftTagBounds(planes[i], px, py, &left, &top, &right, &bottom);
      }
      constexpr int kTagHitPadding = 12;
      hit = pointInRect(x, y, left - kTagHitPadding, top - kTagHitPadding,
                        right + kTagHitPadding, bottom + kTagHitPadding);
    }

    if (!hit) {
      continue;
    }

    const int32_t candidate_alt =
        (planes[i].alt_ft >= 0) ? planes[i].alt_ft : INT32_MIN;
    if (!found || candidate_alt > best_alt_ft ||
        (candidate_alt == best_alt_ft && d < best_dist_sq)) {
      best_alt_ft = candidate_alt;
      best_dist_sq = d;
      *selected = planes[i];
      found = true;
    }
  }
  return found;
}

const char* textOrUnknown(const char* text) {
  return (text != nullptr && text[0] != '\0') ? text : "UNKNOWN";
}

const char* squawkOrUkn(const char* text) {
  return (text != nullptr && text[0] != '\0') ? text : "UKN";
}

// Map ICAO aircraft type codes to manufacturers
const char* getAircraftManufacturer(const char* type_code) {
  if (type_code == nullptr || type_code[0] == '\0') {
    return "UNKNOWN";
  }

  // Normalize to uppercase for case-insensitive matching
  char uc[8];
  size_t ui = 0;
  while (ui < sizeof(uc) - 1 && type_code[ui] != '\0') {
    uc[ui] = static_cast<char>(toupper(static_cast<unsigned char>(type_code[ui])));
    ++ui;
  }
  uc[ui] = '\0';
  type_code = uc;

  // --- A ---
  if (strncmp(type_code, "AA", 2) == 0) return "GRUMMAN";     // AA1, AA5 Grumman American
  if (strncmp(type_code, "AT", 2) == 0) return "ATR";         // ATR42, ATR72 (before A→Airbus)
  if (type_code[0] == 'A') return "AIRBUS";                   // A320, A330, A380, etc.

  // --- B: Beechcraft/Bell before Boeing ---
  if (strncmp(type_code, "BE", 2) == 0) return "BEECHCRAFT";  // BE20/BE36/BE58/BE9L King Air, Bonanza, Baron
  if (strncmp(type_code, "B7", 2) == 0) return "BOEING";      // B737/B747/B757/B767/B777/B787
  if (type_code[0] == 'B' && isdigit(static_cast<unsigned char>(type_code[1])) &&
      type_code[1] != '7') return "BELL";                     // B06/B212/B412/B427/B429
  if (type_code[0] == 'B') return "BOEING";                   // BCS, etc. fallback

  // --- C: Cessna before Bombardier ---
  if (type_code[0] == 'C' && isdigit(static_cast<unsigned char>(type_code[1]))) return "CESSNA";
  if (type_code[0] == 'C') return "BOMBARDIER";               // CRJ, CRX, CS1, CS3

  // --- D ---
  if (strncmp(type_code, "DA", 2) == 0) return "DIAMOND";     // DA20/DA40/DA42/DA62
  if (strncmp(type_code, "DC", 2) == 0) return "MD/DC";       // Douglas DC-9, etc.
  if (strncmp(type_code, "DH", 2) == 0) return "DASH";        // DHC Dash 8, etc.

  // --- E: Extra before Embraer ---
  if (strncmp(type_code, "EA", 2) == 0) return "EXTRA";       // EA50 Extra 500
  if (type_code[0] == 'E') return "EMBRAER";                  // E170/E190/E50P/E55P

  // --- F: Dassault before Fokker ---
  if (strncmp(type_code, "FA", 2) == 0) return "DASSAULT";    // FA50/FA7X Falcon
  if (strncmp(type_code, "F9", 2) == 0) return "DASSAULT";    // F900 Falcon 900
  if (type_code[0] == 'F') return "FOKKER";                   // F28/F70/F100

  // --- G: Bombardier Global before Gulfstream ---
  if (strncmp(type_code, "GL", 2) == 0) return "BOMBARDIER";  // GL5T/GL7T Global
  if (type_code[0] == 'G') return "GULFSTREAM";               // G280/G450/G550/G650

  // --- L ---
  if (strncmp(type_code, "LJ", 2) == 0) return "LEARJET";     // LJ35/LJ45/LJ60

  // --- M ---
  if (strncmp(type_code, "MD", 2) == 0) return "MD/DC";       // MD-80/MD-11
  if (strncmp(type_code, "M20", 3) == 0) return "MOONEY";     // M20P/M20T/M20V

  // --- P: Pilatus before Piper ---
  if (strncmp(type_code, "PC", 2) == 0) return "PILATUS";     // PC12/PC24
  if (strncmp(type_code, "PA", 2) == 0 ||
      strncmp(type_code, "P28", 3) == 0 ||
      strncmp(type_code, "P32", 3) == 0) return "PIPER";      // PA28/PA32/PA44/P28A

  // --- R: Van's before Robinson ---
  if (strncmp(type_code, "RV", 2) == 0) return "VAN'S";       // RV-6/7/8/9/10/12
  if (type_code[0] == 'R' &&
      isdigit(static_cast<unsigned char>(type_code[1]))) return "ROBINSON"; // R22/R44/R66

  // --- S ---
  if (strncmp(type_code, "SA", 2) == 0) return "SAAB";        // SAAB 2000/340
  if (strncmp(type_code, "SR", 2) == 0) return "CIRRUS";      // SR20/SR22/SR2T
  if (strncmp(type_code, "S10", 3) == 0 ||
      strncmp(type_code, "S11", 3) == 0) return "STINSON";    // S108 Voyager
  if (type_code[0] == 'S' &&
      isdigit(static_cast<unsigned char>(type_code[1]))) return "SIKORSKY"; // S61/S76/S92

  // --- T ---
  if (strncmp(type_code, "TBM", 3) == 0) return "SOCATA";     // TBM700/850/900/930/960

  return "OTHER";
}

void drawFittedString(const char* text, int x, int y, int max_w,
                      textdatum_t datum) {
  char fitted[64];
  strncpy(fitted, textOrUnknown(text), sizeof(fitted) - 1);
  fitted[sizeof(fitted) - 1] = '\0';

  size_t len = strlen(fitted);
  while (len > 3 && s_draw->textWidth(fitted) > max_w) {
    fitted[len - 1] = '\0';
    --len;
  }
  if (strlen(fitted) < strlen(textOrUnknown(text)) && len > 3) {
    fitted[len - 3] = '.';
    fitted[len - 2] = '.';
    fitted[len - 1] = '.';
    fitted[len] = '\0';
  }

  s_draw->setTextDatum(datum);
  s_draw->drawString(fitted, x, y);
}

void drawDetailCell(int x, int y, int w, int h, const char* label,
                    const char* value, bool right_justify,
                    uint16_t value_color) {
  if (label == nullptr || label[0] == '\0') {
    return;
  }
  const uint16_t cell_bg = tft.color565(12, 18, 22);
  const uint16_t cell_border = radar::kColorGrid;
  tft.fillRoundRect(x, y, w, h, 8, cell_bg);
  tft.drawRoundRect(x, y, w, h, 8, cell_border);

  const int content_x = right_justify ? (x + w - 10) : (x + 10);
  const int content_w = w - 20;
  const int label_y = y + 8;
  const textdatum_t datum = right_justify ? textdatum_t::top_right
                                          : textdatum_t::top_left;

  displayFontSetBitmap(*s_draw, &fonts::FreeSansBold9pt7b);
  s_draw->setTextColor(tft.color565(180, 210, 220), cell_bg);
  const int label_h = s_draw->fontHeight();
  drawFittedString(label, content_x, label_y, content_w, datum);

  displayFontSetBitmap(*s_draw, &fonts::FreeSansBold12pt7b);
  s_draw->setTextColor(value_color, cell_bg);
  const int value_y = label_y + label_h + 4;
  drawFittedString(value, content_x, value_y, content_w, datum);
}

void drawAircraftDetail() {
  initPalette();
  const unsigned long start_ms = millis();
  const DrawScope scope(tft);
  displayFontEnsureLoaded(tft);
  tft.fillScreen(radar::kColorBackground);
  tft.setTextColor(radar::kColorLabel, radar::kColorBackground);

  const char* callsign = textOrUnknown(s_selected_aircraft.callsign);
  const char* manufacturer = getAircraftManufacturer(s_selected_aircraft.type);

  char lat_buf[24];
  snprintf(lat_buf, sizeof(lat_buf), "%.5f", s_selected_aircraft.lat);

  char lon_buf[24];
  snprintf(lon_buf, sizeof(lon_buf), "%.5f", s_selected_aircraft.lon);

  char heading[24];
  snprintf(heading, sizeof(heading), "%.0f deg", s_selected_aircraft.nose_deg);

  char bearing_buf[24];
  float dx_km = 0.0f;
  float dy_km = 0.0f;
  float dist_km = 0.0f;
  offsetKmFromCenter(s_selected_aircraft.lat, s_selected_aircraft.lon,
                     &dx_km, &dy_km, &dist_km);
  float brg_deg = atan2f(dx_km, dy_km) * 57.2957795f;
  if (brg_deg < 0.0f) {
    brg_deg += 360.0f;
  }
  snprintf(bearing_buf, sizeof(bearing_buf), "%.0f deg", brg_deg);

  char speed[24];
  if (s_selected_aircraft.gs_knots > 0.0f) {
    snprintf(speed, sizeof(speed), "%.0f kt", s_selected_aircraft.gs_knots);
  } else {
    strncpy(speed, "UNKNOWN", sizeof(speed) - 1);
    speed[sizeof(speed) - 1] = '\0';
  }

  char alt_ft_buf[24];
  if (s_selected_aircraft.alt_ft >= 0) {
    snprintf(alt_ft_buf, sizeof(alt_ft_buf), "%ld", static_cast<long>(s_selected_aircraft.alt_ft));
  } else {
    strncpy(alt_ft_buf, "UNKNOWN", sizeof(alt_ft_buf) - 1);
    alt_ft_buf[sizeof(alt_ft_buf) - 1] = '\0';
  }

  char range_buf[24];
  if (radar::useMiles()) {
    constexpr float kKmPerMile = 1.609344f;
    snprintf(range_buf, sizeof(range_buf), "%.1f mi", dist_km / kKmPerMile);
  } else {
    snprintf(range_buf, sizeof(range_buf), "%.1f km", dist_km);
  }

  char vrate_buf[24];
  if (s_selected_aircraft.vert_rate_fpm != services::adsb::kInvalidVerticalRateFpm) {
    const long vrate = static_cast<long>(s_selected_aircraft.vert_rate_fpm);
    const char* pointer = "";
    if (vrate > 0) {
      pointer = " ^";
    } else if (vrate < 0) {
      pointer = " v";
    }
    snprintf(vrate_buf, sizeof(vrate_buf), "%ld fpm%s", vrate, pointer);
  } else {
    strncpy(vrate_buf, "UNKNOWN", sizeof(vrate_buf) - 1);
    vrate_buf[sizeof(vrate_buf) - 1] = '\0';
  }

  const char* type = textOrUnknown(s_selected_aircraft.type);
  const char* squawk = squawkOrUkn(s_selected_aircraft.squawk);
  const char* category = textOrUnknown(s_selected_aircraft.category);
  const char* dep_icao = textOrUnknown(s_selected_aircraft.dep_icao);
  const char* dest_icao = textOrUnknown(s_selected_aircraft.dest_icao);
  const bool is_local_vfr = (strcmp(s_selected_aircraft.squawk, "1200") == 0);
  const bool has_good_route = !is_local_vfr &&
                              s_selected_aircraft.dep_icao[0] != '\0' &&
                              s_selected_aircraft.dest_icao[0] != '\0' &&
                              s_selected_aircraft.route_quality ==
                                  services::adsb::RouteQuality::kConfirmed;
  const char* pos_left_label = has_good_route ? "DEP" : "LAT";
  const char* pos_left_value = has_good_route ? dep_icao : lat_buf;
  const char* pos_right_label = has_good_route ? "DEST" : "LON";
  const char* pos_right_value = has_good_route ? dest_icao : lon_buf;
  uint16_t route_value_color = radar::kColorLabel;
  if (s_selected_aircraft.route_quality == services::adsb::RouteQuality::kConfirmed) {
    route_value_color = tft.color565(80, 220, 120);
  } else if (s_selected_aircraft.route_quality ==
             services::adsb::RouteQuality::kInferred) {
    route_value_color = tft.color565(255, 190, 70);
  } else if (s_selected_aircraft.route_quality ==
             services::adsb::RouteQuality::kInvalid) {
    route_value_color = tft.color565(255, 96, 96);
  }

  displayFontSetBitmap(tft, &fonts::FreeSansBold18pt7b);
  drawFittedString(callsign, config::kDisplayWidth / 2, 20,
                   config::kDisplayWidth - 40, textdatum_t::top_center);

  tft.drawFastHLine(24, 68, config::kDisplayWidth - 48, radar::kColorGrid);

  constexpr int kLeft = 28;
  constexpr int kRight = 28;
  constexpr int kGapX = 12;
  constexpr int kTop = 82;
  constexpr int kCellH = 56;
  constexpr int kGapY = 8;
  constexpr int kCols = 2;
  constexpr int kRows = 6;
  const int cell_w = (config::kDisplayWidth - kLeft - kRight - kGapX) / kCols;

  struct DetailField {
    const char* label;
    const char* value;
    uint16_t value_color;
  };

  const DetailField fields[kRows * kCols] = {
      {"MANUFACTURER", manufacturer, radar::kColorLabel},
      {"TYPE", type, radar::kColorLabel},
      {pos_left_label, pos_left_value,
       has_good_route ? route_value_color : radar::kColorLabel},
      {pos_right_label, pos_right_value,
       has_good_route ? route_value_color : radar::kColorLabel},
      {"HEADING", heading, radar::kColorLabel},
      {"GS", speed, radar::kColorLabel},
      {"ALT FT", alt_ft_buf, radar::kColorLabel},
      {"V RATE", vrate_buf, radar::kColorLabel},
      {"RANGE", range_buf, radar::kColorLabel},
      {"BRG", bearing_buf, radar::kColorLabel},
      {"SQUAWK", squawk, radar::kColorLabel},
      {"CATEGORY", category, radar::kColorLabel},
  };

  for (int r = 0; r < kRows; ++r) {
    const int y = kTop + r * (kCellH + kGapY);
    for (int c = 0; c < kCols; ++c) {
      const int x = (c == 0) ? kLeft : (kLeft + cell_w + kGapX);
      const int idx = r * kCols + c;
      drawDetailCell(x, y, cell_w, kCellH, fields[idx].label, fields[idx].value,
                     c == 0, fields[idx].value_color);
    }
  }

  tft.setTextDatum(textdatum_t::top_left);
  
  const unsigned long elapsed_ms = millis() - start_ms;
  PR_SERIAL.printf("[detail] draw took %u ms\n", elapsed_ms);
}

// Usable half-width of the round panel for a text box spanning [y_top, y_bottom].
int roundSafeHalfWidth(int y_top, int y_bottom) {
  constexpr float kEdgeInsetPx = 12.0f;
  const float radius = static_cast<float>(radar::kCenterX) - kEdgeInsetPx;
  const int dy = std::max(std::abs(y_top - radar::kCenterY),
                          std::abs(y_bottom - radar::kCenterY));
  const float distance = static_cast<float>(dy);
  if (distance >= radius) return 0;
  return static_cast<int>(sqrtf(radius * radius - distance * distance));
}

// Draws a horizontally centred line, shrinking the font until it fits the chord.
void drawBriefingLine(const char* text, int y, uint16_t color) {
  const lgfx::v1::GFXfont* candidates[] = {&fonts::FreeSansBold12pt7b,
                                           &fonts::FreeSansBold9pt7b,
                                           &fonts::FreeSans9pt7b};
  for (const auto* font : candidates) {
    displayFontSetBitmap(tft, font);
    const int half = roundSafeHalfWidth(y, y + tft.fontHeight());
    if (half > 0 && tft.textWidth(text) <= half * 2) break;
  }
  tft.setTextDatum(textdatum_t::top_center);
  tft.setTextColor(color, radar::kColorBackground);
  tft.drawString(text, radar::kCenterX, y);
}

void drawAirportBriefing() {
  const DrawScope scope(tft);
  tft.fillScreen(radar::kColorBackground);
  const uint8_t slot = services::location::activeLocationIndex();
  const auto* locations = services::location::savedLocations();
  const bool saved = slot < services::location::kMaxSavedLocations && locations[slot].valid;
  const char* airport = saved ? locations[slot].name : "CUSTOM LOCATION";

  displayFontSetBitmap(tft, &fonts::FreeSansBold18pt7b);
  tft.setTextDatum(textdatum_t::top_center);
  tft.setTextColor(radar::kColorLabel, radar::kColorBackground);
  tft.drawString(airport, radar::kCenterX, 56);

  const uint16_t label = tft.color565(160, 205, 220);
  constexpr int kFirstLineY = 128;
  constexpr int kLineSpacing = 44;
  const char* metar = services::weather::briefingMetarDecoded();

  if (services::weather::briefingMetarPending()) {
    drawBriefingLine("Updating METAR...", radar::kCenterY - 20, label);
  } else if (metar[0] == '\0') {
    drawBriefingLine("METAR unavailable", radar::kCenterY - 40, label);
    drawBriefingLine("Tap to retry", radar::kCenterY + 4, label);
  } else {
    char decoded[256];
    strlcpy(decoded, metar, sizeof(decoded));
    int y = kFirstLineY;
    char* line_text = strtok(decoded, "\n");
    while (line_text != nullptr && y + kLineSpacing < radar::kSize - 120) {
      drawBriefingLine(line_text, y, radar::kColorLabel);
      y += kLineSpacing;
      line_text = strtok(nullptr, "\n");
    }
  }

  displayFontSetBitmap(tft, &fonts::FreeSans9pt7b);
  const uint32_t obs_unix = services::weather::briefingMetarObsUnix();
  if (obs_unix > 0) {
    const time_t obs_time = static_cast<time_t>(obs_unix);
    const tm* local_tm = localtime(&obs_time);
    if (local_tm != nullptr) {
      char time_str[32];
      snprintf(time_str, sizeof(time_str), "METAR %04d-%02d-%02d %02d:%02d",
               local_tm->tm_year + 1900, local_tm->tm_mon + 1, local_tm->tm_mday,
               local_tm->tm_hour, local_tm->tm_min);
      tft.setTextDatum(textdatum_t::bottom_center);
      tft.setTextColor(tft.color565(100, 150, 160), radar::kColorBackground);
      // Kept well inside the round bezel; the panel corners are not visible.
      tft.drawString(time_str, radar::kCenterX, radar::kSize - 46);
    }
  }

  drawBriefingLine("Tap to return", radar::kSize - 100, label);
  tft.setTextDatum(textdatum_t::top_left);
}

// Collects the slot indices of configured (valid) saved locations, skipping
// empty slots so the picker doesn't waste rows on unusable entries.
uint8_t collectValidLocationSlots(const services::location::SavedLocation* locations,
                                  uint8_t* out_slots) {
  uint8_t count = 0;
  for (uint8_t slot = 0; slot < services::location::kMaxSavedLocations; ++slot) {
    if (locations[slot].valid) {
      out_slots[count++] = slot;
    }
  }
  return count;
}

constexpr int kLocationRowTop = 55;
constexpr int kLocationRowBottom = radar::kSize - 44;
constexpr int kLocationRowMaxHeight = 70;

int locationRowHeight(uint8_t valid_count) {
  if (valid_count == 0) {
    return kLocationRowMaxHeight;
  }
  return std::min(kLocationRowMaxHeight,
                  (kLocationRowBottom - kLocationRowTop) / static_cast<int>(valid_count));
}

void drawLocationPicker() {
  const DrawScope scope(tft);
  tft.fillScreen(radar::kColorBackground);
  displayFontSetBitmap(tft, &fonts::FreeSansBold18pt7b);
  tft.setTextDatum(textdatum_t::top_center);
  tft.setTextColor(radar::kColorLabel, radar::kColorBackground);
  tft.drawString("LOCATIONS", radar::kCenterX, 14);
  const auto* locations = services::location::savedLocations();
  const uint8_t active = services::location::activeLocationIndex();

  uint8_t valid_slots[services::location::kMaxSavedLocations];
  const uint8_t valid_count = collectValidLocationSlots(locations, valid_slots);

  if (valid_count == 0) {
    displayFontSetBitmap(tft, &fonts::FreeSansBold12pt7b);
    tft.setTextDatum(textdatum_t::middle_center);
    tft.setTextColor(radar::kColorLabel, radar::kColorBackground);
    tft.drawString("No saved locations", radar::kCenterX, radar::kCenterY);
  } else {
    const int row_height = locationRowHeight(valid_count);
    for (uint8_t i = 0; i < valid_count; ++i) {
      const uint8_t slot = valid_slots[i];
      const int y = kLocationRowTop + i * row_height;
      const bool selected = slot == active;
      const uint16_t background = selected ? tft.color565(22, 68, 40) : tft.color565(18, 28, 36);
      const uint16_t border = selected ? tft.color565(100, 220, 120) : tft.color565(56, 100, 126);
      tft.fillRoundRect(42, y, 396, row_height - 3, 5, background);
      tft.drawRoundRect(42, y, 396, row_height - 3, 5, border);
      displayFontSetBitmap(tft, &fonts::FreeSansBold12pt7b);
      tft.setTextDatum(textdatum_t::middle_left);
      tft.setTextColor(radar::kColorLabel, background);
      char label[24];
      snprintf(label, sizeof(label), "%u  %s", static_cast<unsigned>(slot + 1),
               locations[slot].name);
      tft.drawString(label, 58, y + (row_height - 3) / 2);
    }
  }
  displayFontSetBitmap(tft, &fonts::FreeSansBold9pt7b);
  tft.setTextDatum(textdatum_t::bottom_center);
  tft.setTextColor(tft.color565(160, 205, 220), radar::kColorBackground);
  tft.drawString("Tap a location to use it - tap bottom to cancel", radar::kCenterX, radar::kSize - 12);
  tft.setTextDatum(textdatum_t::top_left);
}

bool ensureFrameSprite() {
  // Always log current state for diagnostics
  static int alloc_count = 0;
  
  if (s_frame_ready) {
    alloc_count++;
    if (alloc_count % 100 == 0) {  // Log every 100 frames to avoid spam
      const uintptr_t buffer_addr = (uintptr_t)s_frame.getBuffer();
      const char* location = (buffer_addr >= 0x3d000000) ? "PSRAM" : "HEAP";
      PR_SERIAL.printf("radar: frame sprite active (frame %d) at %p in %s\n", alloc_count, s_frame.getBuffer(), location);
    }
    return true;
  }
  
  PR_SERIAL.printf("radar: allocating frame sprite (attempt %d)...\n", ++alloc_count);
  
  s_frame.deleteSprite();  // Free any existing buffer
  s_frame.setColorDepth(8);  // 8-bit: 230KB per sprite
  
  // Use PSRAM for the frame buffer — this keeps ~230KB of internal heap free
  // for TLS (ADSB.fi HTTPS), JSON parsing, and WiFi stack.
  // pushSprite() performs a synchronous DMA flush before returning, so there
  // is no race condition between CPU writes and display reads at push time.
  s_frame.setPsram(true);
  
  if (!s_frame.createSprite(radar::kSize, radar::kSize)) {
    PR_SERIAL.printf("radar: frame sprite allocation FAILED (Heap: %u)\n", ESP.getFreeHeap());
    s_sprite_diags[0].allocated = false;
    s_sprite_diags[0].buffer_addr = 0;
    s_sprite_diags[0].location = "FAILED";
    s_sprite_diags[0].timestamp_ms = millis();
    return false;
  }
  
  const uintptr_t buffer_addr = (uintptr_t)s_frame.getBuffer();
  const char* location = (buffer_addr >= 0x3d000000) ? "PSRAM" : "HEAP";
  PR_SERIAL.printf("radar: frame sprite SUCCESS (%ux%u 8-bit) at %p in %s (heap: %u)\n",
                radar::kSize, radar::kSize, s_frame.getBuffer(), location, ESP.getFreeHeap());
  
  // Store diagnostic info
  s_sprite_diags[0].allocated = true;
  s_sprite_diags[0].buffer_addr = buffer_addr;
  s_sprite_diags[0].location = location;
  s_sprite_diags[0].timestamp_ms = millis();
  
  s_frame_ready = true;
  return true;
}

bool ensureRadarBgSprite() {
  // A second map background sprite changes the established indexed-frame
  // rendering behavior. Draw the map directly into the regular frame instead.
  return true;
}

bool ensureClockBgSprite() {
  // Disabled: Background sprite caching uses too much heap (230KB).
  // Direct drawing to s_frame via fallback path is used instead.
  // This frees ~460KB total for ADS-B and WiFi operations.
  return false;
}

template <typename Gfx>
void drawClockBackgroundFace(Gfx& gfx, int cx, int cy, int radius) {
  gfx.fillScreen(radar::kColorBackground);
  gfx.fillCircle(cx, cy, radius, radar::kColorBackground);
  const int ring_radius = std::min(radius + 10, radar::kCenterX - 2);
  const uint16_t clock_ring_color = config::kDisplayRgbOrder
                                        ? tft.color565(220, 120, 40)
                                        : tft.color565(40, 120, 220);
  const bool muted_alarm_active = radar::alarmEnabled() && radar::isAlarmActive() &&
                                  radar::isAlarmMuted();
  const int ring_thickness = std::max(1, static_cast<int>(radar::kGridStrokeHalfWidth * 2.0f));

  auto drawFullRing = [&]() {
    for (int i = 0; i < ring_thickness && (ring_radius - i) > 0; ++i) {
      gfx.drawCircle(cx, cy, ring_radius - i, clock_ring_color);
    }
  };

  if (!muted_alarm_active) {
    drawFullRing();
  } else {
    static long s_clock_ring_last_minute = -1;
    static float s_clock_ring_last_deg = -1.0f;
    static bool s_clock_ring_initialized = false;

    float sweep_deg = 0.0f;
    long minute_index = static_cast<long>(millis() / 60000UL);
    if (timeSync_isSynced()) {
      const uint64_t utc_ms = timeSync_getUnixTimeMs();
      const time_t local_sec =
          tzCalc_getLocalTimeFromCache(static_cast<time_t>(utc_ms / 1000ULL));
      const int second_of_minute = static_cast<int>((local_sec % 60 + 60) % 60);
      const float subsecond = static_cast<float>(utc_ms % 1000ULL) / 1000.0f;
      sweep_deg = (static_cast<float>(second_of_minute) + subsecond) * 6.0f;
      minute_index = static_cast<long>(local_sec / 60);
    } else {
      sweep_deg = (static_cast<float>(millis() % 60000UL) / 1000.0f) * 6.0f;
    }

    const bool erase_phase = (minute_index % 2L) == 0L;
    const bool minute_changed = !s_clock_ring_initialized || minute_index != s_clock_ring_last_minute;
    const bool wrapped = s_clock_ring_initialized && sweep_deg < s_clock_ring_last_deg;

    constexpr float kPi = 3.14159265359f;
    constexpr float kStepDeg = 2.0f;
    auto drawProgressRing = [&](int ring_r) {
      for (float deg = 0.0f; deg < 360.0f; deg += kStepDeg) {
        const float mid_deg = deg + (kStepDeg * 0.5f);
        const bool visible = erase_phase ? (mid_deg > sweep_deg) : (mid_deg <= sweep_deg);
        if (!visible) {
          continue;
        }

        const float a0 = (deg - 90.0f) * kPi / 180.0f;
        const float a1 = ((deg + kStepDeg) - 90.0f) * kPi / 180.0f;
        const int x0 = cx + static_cast<int>(lroundf(cosf(a0) * ring_r));
        const int y0 = cy + static_cast<int>(lroundf(sinf(a0) * ring_r));
        const int x1 = cx + static_cast<int>(lroundf(cosf(a1) * ring_r));
        const int y1 = cy + static_cast<int>(lroundf(sinf(a1) * ring_r));
        gfx.drawWideLine(x0, y0, x1, y1, 1.0f, clock_ring_color);
      }
    };

    if (minute_changed || wrapped) {
      s_clock_ring_last_minute = minute_index;
      s_clock_ring_last_deg = sweep_deg;
      s_clock_ring_initialized = true;
    }

    drawProgressRing(ring_radius);
    for (int i = 1; i < ring_thickness && (ring_radius - i) > 0; ++i) {
      drawProgressRing(ring_radius - i);
    }
  }

  {
    const DrawScope scope(gfx);
    displayFontSetBitmap(*s_draw, s_clock_gfx);
    s_draw->setTextSize(1.4f);
    s_draw->setTextColor(radar::kColorLabel, radar::kColorBackground);
    s_draw->setTextDatum(textdatum_t::middle_center);

    int max_digit_w = 0;
    char digit_buf[3];
    for (int i = 1; i <= 12; ++i) {
      snprintf(digit_buf, sizeof(digit_buf), "%d", i);
      const int w = s_draw->textWidth(digit_buf);
      if (w > max_digit_w) {
        max_digit_w = w;
      }
    }
    const int digit_h = s_draw->fontHeight();
    const int half_w = (max_digit_w + 1) / 2;
    const int half_h = (digit_h + 1) / 2;
    constexpr int kEdgePadPx = 4;
    const int limit_x = std::min(cx - (half_w + kEdgePadPx),
                                 (radar::kSize - 1 - cx) - (half_w + kEdgePadPx));
    const int limit_y = std::min(cy - (half_h + kEdgePadPx),
                                 (radar::kSize - 1 - cy) - (half_h + kEdgePadPx));
    const int marker_radius = std::max(0, std::min(radius - 26, std::min(limit_x, limit_y)));

    const float kPi = 3.14159265359f;
    for (int i = 1; i <= 12; ++i) {
      const float angle_rad = (i - 3) * kPi / 6.0f;  // rotate 12 to top
      const int x = cx + static_cast<int>(cosf(angle_rad) * marker_radius);
      const int y = cy + static_cast<int>(sinf(angle_rad) * marker_radius);

      char digit_str[3];
      snprintf(digit_str, sizeof(digit_str), "%d", i);
      s_draw->drawString(digit_str, x, y);
    }

    drawCenterDot(cx, cy);
  }

  gfx.setTextDatum(textdatum_t::top_left);
}

// Menu item positions for touch detection and settings page rendering
struct SettingsMenuRect {
  int y_top;
  int y_bottom;
  radar::SettingsMenuItem item;
};

static SettingsMenuRect g_settings_menu_rects[3];

void drawSettingsPage() {
  // Vertical menu in center of round display
  initPalette();
  s_draw->fillScreen(radar::kColorBackground);
  
  const int cx = radar::kCenterX;
  const int cy = radar::kCenterY;
  const uint16_t text_color = radar::kColorLabel;
  
  // Title (larger)
  displayFontSetBitmap(*s_draw, &fonts::FreeSansBold24pt7b);
  s_draw->setTextColor(text_color, radar::kColorBackground);
  s_draw->setTextDatum(textdatum_t::top_center);
  s_draw->drawString("SETTINGS", cx, 20);
  
  // Menu items (18pt, with better spacing)
  displayFontSetBitmap(*s_draw, &fonts::FreeSansBold18pt7b);
  int y = 100;
  const int label_to_value = 35;   // Space between label and value
  const int item_spacing = 85;     // Space to next item
  const uint16_t highlight = tft.color565(100, 200, 100);
  int menu_idx = 0;
  
  // Night Mode
  g_settings_menu_rects[menu_idx].y_top = y;
  s_draw->setTextColor(text_color, radar::kColorBackground);
  s_draw->drawString("NIGHT MODE", cx, y);
  s_draw->setTextColor(highlight, radar::kColorBackground);
  char nm_status[24];
  snprintf(nm_status, sizeof(nm_status), "%s %s-%s",
           radar::nightModeEnabled() ? "ON" : "OFF",
           radar::nightModeStart(), radar::nightModeEnd());
  s_draw->drawString(nm_status, cx, y + label_to_value);
  g_settings_menu_rects[menu_idx].y_bottom = y + item_spacing;
  g_settings_menu_rects[menu_idx].item = radar::SettingsMenuItem::kNightMode;
  menu_idx++;
  y += item_spacing;
  
  // Display Mode
  g_settings_menu_rects[menu_idx].y_top = y;
  s_draw->setTextColor(text_color, radar::kColorBackground);
  s_draw->drawString("DISPLAY MODE", cx, y);
  s_draw->setTextColor(highlight, radar::kColorBackground);
  const char* mode_str = "AUTO";
  if (radar::displayMode() == radar::DisplayMode::kClock) {
    mode_str = "CLOCK";
  } else if (radar::displayMode() == radar::DisplayMode::kRadar) {
    mode_str = "RADAR";
  } else if (radar::displayMode() == radar::DisplayMode::kMetar) {
    mode_str = "METAR";
  } else if (radar::displayMode() == radar::DisplayMode::kRadarMetar) {
    mode_str = "RADAR + METAR";
  }
  s_draw->drawString(mode_str, cx, y + label_to_value);
  g_settings_menu_rects[menu_idx].y_bottom = y + item_spacing;
  g_settings_menu_rects[menu_idx].item = radar::SettingsMenuItem::kDisplayMode;
  menu_idx++;
  y += item_spacing;
  
  // Alarm
  g_settings_menu_rects[menu_idx].y_top = y;
  s_draw->setTextColor(text_color, radar::kColorBackground);
  s_draw->drawString("ALARM", cx, y);
  s_draw->setTextColor(highlight, radar::kColorBackground);
  char alarm_status[24];
  snprintf(alarm_status, sizeof(alarm_status), "%s %s",
           radar::alarmEnabled() ? "ON" : "OFF",
           radar::alarmTime());
  s_draw->drawString(alarm_status, cx, y + label_to_value);
  g_settings_menu_rects[menu_idx].y_bottom = y + item_spacing;
  g_settings_menu_rects[menu_idx].item = radar::SettingsMenuItem::kAlarm;
  
  // Bottom hint
  displayFontSetBitmap(*s_draw, &fonts::FreeSansBold12pt7b);
  s_draw->setTextColor(tft.color565(150, 150, 150), radar::kColorBackground);
  s_draw->setTextDatum(textdatum_t::bottom_center);
  s_draw->drawString("Hold 3s anywhere to exit", cx, radar::kSize - 15);
}

// Double-buffered frame: composite the grid AND aircraft into the off-screen
// sprite, then blit it to the panel in a single pushSprite. Because the panel
// is updated in one pass, labels never show an erase/redraw gap — no flicker.
void renderFrame() {
  // Update alarm trigger/buzzer state continuously
  updateAlarmBuzzer();
  // Default emergency request to off each frame unless radar drawing sets it.
  updateEmergencyBuzzer(false);
  if (metarDisplayShouldRender()) {
    metarDisplayDraw();
    return;
  }

  if (s_view_mode == ui::radar::ViewMode::kDetail) {
    drawAircraftDetail();
    return;
  }
  
  if (s_view_mode == ui::radar::ViewMode::kSettings) {
    drawSettingsPage();
    return;
  }

  const unsigned long now_ms = millis();
  size_t aircraft_count = 0;
  refreshAircraftSnapshot(&aircraft_count);
  if (aircraft_count > 0) {
    s_last_nonzero_aircraft_ms = now_ms;
  }
  const bool aircraft_recently_seen =
      (s_last_nonzero_aircraft_ms != 0) &&
      ((now_ms - s_last_nonzero_aircraft_ms) < kAircraftPresenceHoldMs);

  const radar::DisplayMode display_mode = radar::effectiveDisplayMode();
  const uint8_t minute_window_sec = radar::clockMinuteWindowSec();
  const bool time_synced = timeSync_isSynced();
  const time_t local_time = time_synced
                                ? tzCalc_getLocalTimeFromCache(timeSync_getUnixTime())
                                : static_cast<time_t>(12 * 60 * 60);
  
  // Check if night mode should override display mode - applies regardless of user selection
  bool show_night_mode = false;
  if (radar::nightModeEnabled()) {
    if (time_synced) {
      // Time is synced, check if we're in the time window
      show_night_mode = isNightModeActive(local_time, radar::nightModeStart(), radar::nightModeEnd());
    } else {
      // Time not synced yet, but night mode is enabled - show night mode
      show_night_mode = true;
    }
  }
  
  if (show_night_mode) {
    // Show existing clock display in night mode
    s_show_clock_mode = true;
    if (ensureClockBgSprite()) {
      if (s_clock_bg_dirty) {
        if (radar::effectiveClockStyle() != radar::ClockStyle::kAnalog) {
          drawDigitalClockBackgroundFace(s_clock_bg);
        } else {
          drawClockBackgroundFace(s_clock_bg, radar::kCenterX, radar::kCenterY,
                                  radar::kGridOuterRadius);
        }
        s_clock_bg_dirty = false;
      }
      s_frame.pushImage(0, 0, radar::kSize, radar::kSize,
                        s_clock_bg.getBuffer());
    } else {
      if (radar::effectiveClockStyle() != radar::ClockStyle::kAnalog) {
        drawDigitalClockBackgroundFace(s_frame);
      } else {
        drawClockBackgroundFace(s_frame, radar::kCenterX, radar::kCenterY,
                                radar::kGridOuterRadius);
      }
    }
    
    // Check if this is a new second for animation
    static time_t last_second = 0;
    bool tick_second = (local_time != last_second);
    if (tick_second) {
      last_second = local_time;
    }
    
    {
      const DrawScope scope(s_frame);
      if (radar::effectiveClockStyle() == radar::ClockStyle::kFlip) {
        drawFlipClockFace(radar::kCenterX, radar::kCenterY, local_time);
      } else if (radar::clockDigitalModeEnabled()) {
        drawDigitalClockFace(radar::kCenterX, radar::kCenterY,
                             radar::kGridOuterRadius, local_time, 0);
      } else {
        drawClockFace(radar::kCenterX, radar::kCenterY, radar::kGridOuterRadius,
                      local_time, tick_second, 0);  // 0 aircraft in night mode
      }
      drawAlarmTouchOverlay();
    }
    s_frame.pushSprite(0, 0);
    s_prev_second_valid = false;
    s_last_sweep_step_ms = 0;
    s_last_sweep_local_sec = static_cast<time_t>(-1);
    return;
  }
  
  struct tm* tm_info = localtime(&local_time);
  const bool minute_clock_window =
      (time_synced && minute_window_sec > 0 && tm_info != nullptr &&
       tm_info->tm_sec < minute_window_sec);
  bool show_clock = false;
  switch (display_mode) {
    case radar::DisplayMode::kRadar:
      show_clock = false;
      break;
    case radar::DisplayMode::kMetar:
    case radar::DisplayMode::kRadarMetar:
      show_clock = false;
      break;
    case radar::DisplayMode::kClock:
      show_clock = true;
      break;
    case radar::DisplayMode::kAuto:
      show_clock = (!aircraft_recently_seen) || minute_clock_window;
      break;
  }
  
  if (show_clock) {
    // Show clock when no aircraft or during the configured minute window.
    s_show_clock_mode = true;

    if (ensureClockBgSprite()) {
      if (s_clock_bg_dirty) {
        if (radar::effectiveClockStyle() != radar::ClockStyle::kAnalog) {
          drawDigitalClockBackgroundFace(s_clock_bg);
        } else {
          drawClockBackgroundFace(s_clock_bg, radar::kCenterX, radar::kCenterY,
                                  radar::kGridOuterRadius);
        }
        s_clock_bg_dirty = false;
      }
      s_frame.pushImage(0, 0, radar::kSize, radar::kSize,
                        s_clock_bg.getBuffer());
    } else {
      if (radar::effectiveClockStyle() != radar::ClockStyle::kAnalog) {
        drawDigitalClockBackgroundFace(s_frame);
      } else {
        drawClockBackgroundFace(s_frame, radar::kCenterX, radar::kCenterY,
                                radar::kGridOuterRadius);
      }
    }
    
    // Check if this is a new second for animation
    static time_t last_second = 0;
    bool tick_second = (local_time != last_second);
    if (tick_second) {
      last_second = local_time;
    }
    
    {
      const DrawScope scope(s_frame);
      if (radar::effectiveClockStyle() == radar::ClockStyle::kFlip) {
        drawFlipClockFace(radar::kCenterX, radar::kCenterY, local_time);
      } else if (radar::clockDigitalModeEnabled()) {
        drawDigitalClockFace(radar::kCenterX, radar::kCenterY,
                             radar::kGridOuterRadius, local_time,
                             aircraft_count);
      } else {
        drawClockFace(radar::kCenterX, radar::kCenterY, radar::kGridOuterRadius,
                      local_time, tick_second, aircraft_count);
      }
      if (!radar::clockOnlyModeEnabled()) {
        drawAdsbFeedNotice(true);
      }
      drawAlarmTouchOverlay();
    }
  } else {
    // Show radar when radar mode is selected, or during auto mode when the
    // clock window is not active.
    s_show_clock_mode = false;
    drawStaticGrid(s_frame);  // opens its own DrawScope(s_frame)
    {
      const DrawScope scope(s_frame);
      drawAircraftCountLabel(radar::kCenterY, aircraft_count);
      drawAircraft();
      drawAdsbFeedNotice();
      drawLocationNameOverlay();
      drawTimeEdgeMarkers(radar::kCenterX, radar::kCenterY, radar::kGridOuterRadius);
      drawAlarmTouchOverlay();
    }
  }
  
  s_frame.pushSprite(0, 0);

  // A full frame blit overwrites the line-only sweep overlay; force the
  // marker task to redraw immediately even within the same second.
  if (!s_show_clock_mode) {
    s_prev_second_valid = false;
    s_last_sweep_step_ms = 0;
    s_last_sweep_local_sec = static_cast<time_t>(-1);
  }
  
  tft.setTextDatum(textdatum_t::top_left);
}

}  // namespace

bool radarDisplayHasEmergency() { return s_has_emergency; }

bool radarDisplaySelectWeatherPage(bool forecast) {
  const ClockWeatherPage target =
      forecast ? ClockWeatherPage::kForecast : ClockWeatherPage::kNow;
  if (target == ClockWeatherPage::kForecast && !services::weather::hasForecast()) {
    return false;
  }
  if (s_clock_weather_page == target) {
    return false;
  }
  s_clock_weather_page = target;
  return true;
}

bool radarDisplayIsForecastPageVisible() {
  return s_clock_weather_page == ClockWeatherPage::kForecast;
}

radar::SettingsMenuItem radarDisplayHandleSettingsTouch(float tap_x, float tap_y) {
  const int tap_y_int = static_cast<int>(tap_y);
  
  // Check which menu item was tapped (y position check, full width)
  for (int i = 0; i < 3; i++) {
    if (tap_y_int >= g_settings_menu_rects[i].y_top && 
        tap_y_int <= g_settings_menu_rects[i].y_bottom) {
      return g_settings_menu_rects[i].item;
    }
  }
  
  return radar::SettingsMenuItem::kNone;
}

void radarDisplayDraw() {
  s_view_mode = ui::radar::ViewMode::kRadar;
  s_detail_opened_ms = 0;
  initPalette();
  initLabelMetrics();
  if (s_radar_bg_ready) {
    s_radar_bg.deleteSprite();
  }
  s_radar_bg_ready = false;
  s_radar_bg_dirty = true;
  s_clock_bg_ready = false;
  s_clock_bg_dirty = true;
  s_prev_second_valid = false;

  if (metarDisplayShouldRender()) {
    metarDisplayDraw();
    return;
  }

  if (ensureFrameSprite()) {
    renderFrame();
    return;
  }

  // Fallback when the sprite can't be allocated: draw straight to the panel.
  updateAlarmBuzzer();
  const DrawScope scope(tft);
  const unsigned long now_ms = millis();
  size_t aircraft_count = 0;
  refreshAircraftSnapshot(&aircraft_count);
  if (aircraft_count > 0) {
    s_last_nonzero_aircraft_ms = now_ms;
  }
  const bool aircraft_recently_seen =
      (s_last_nonzero_aircraft_ms != 0) &&
      ((now_ms - s_last_nonzero_aircraft_ms) < kAircraftPresenceHoldMs);
  const radar::DisplayMode display_mode = radar::effectiveDisplayMode();
  const bool clock_only_mode = (display_mode == radar::DisplayMode::kClock);
  const uint8_t minute_window_sec = radar::clockMinuteWindowSec();
  const bool time_synced = timeSync_isSynced();
  const time_t local_time = time_synced
                                ? tzCalc_getLocalTimeFromCache(timeSync_getUnixTime())
                                : static_cast<time_t>(12 * 60 * 60);
  struct tm* tm_info = localtime(&local_time);
  const bool minute_clock_window =
      (time_synced && minute_window_sec > 0 && tm_info != nullptr &&
       tm_info->tm_sec < minute_window_sec);
  const bool show_clock = clock_only_mode ||
                          (display_mode == radar::DisplayMode::kAuto &&
                           (!aircraft_recently_seen || minute_clock_window));
  s_show_clock_mode = show_clock;

  if (show_clock) {
    if (radar::effectiveClockStyle() != radar::ClockStyle::kAnalog) {
      drawDigitalClockBackgroundFace(tft);
    } else {
      drawClockBackgroundFace(tft, radar::kCenterX, radar::kCenterY,
                              radar::kGridOuterRadius);
    }
    static time_t last_second = 0;
    const bool tick_second = (local_time != last_second);
    if (tick_second) {
      last_second = local_time;
    }
    if (radar::effectiveClockStyle() == radar::ClockStyle::kFlip) {
      drawFlipClockFace(radar::kCenterX, radar::kCenterY, local_time);
    } else if (radar::clockDigitalModeEnabled()) {
      drawDigitalClockFace(radar::kCenterX, radar::kCenterY,
                           radar::kGridOuterRadius, local_time,
                           aircraft_count);
    } else {
      drawClockFace(radar::kCenterX, radar::kCenterY, radar::kGridOuterRadius,
                    local_time, tick_second, aircraft_count);
    }
    if (!radar::clockOnlyModeEnabled()) {
      drawAdsbFeedNotice(true);
    }
    drawAlarmTouchOverlay();
  } else {
    drawStaticGrid(tft);
    drawAircraftCountLabel(radar::kCenterY, aircraft_count);
    drawAircraft();
    drawAdsbFeedNotice();
    drawLocationNameOverlay();
    drawTimeEdgeMarkers(radar::kCenterX, radar::kCenterY,
                        radar::kGridOuterRadius);
    drawAlarmTouchOverlay();
    s_prev_second_valid = false;
    s_last_sweep_step_ms = 0;
    s_last_sweep_local_sec = static_cast<time_t>(-1);
  }
  tft.setTextDatum(textdatum_t::top_left);
}

void radarDisplayRefreshAircraft() {
  if (metarDisplayShouldRender()) {
    return;
  }
  if (s_view_mode == ui::radar::ViewMode::kDetail || 
  s_view_mode == ui::radar::ViewMode::kSettings ||
      s_view_mode == ui::radar::ViewMode::kBriefing ||
      s_view_mode == ui::radar::ViewMode::kLocationPicker) {
    return;
  }

  initPalette();

  if (ensureFrameSprite()) {
    renderFrame();
    return;
  }

  radarDisplayDraw();
}

void radarDisplayRedrawCurrentView() {
  initPalette();

  if (s_view_mode == ui::radar::ViewMode::kDetail) {
    drawAircraftDetail();
    return;
  }

  if (s_view_mode == ui::radar::ViewMode::kBriefing) {
    drawAirportBriefing();
    return;
  }

  if (s_view_mode == ui::radar::ViewMode::kLocationPicker) {
    drawLocationPicker();
    return;
  }

  radarDisplayRefreshAircraft();
}

bool radarDisplayHandleTouch(int x, int y) {
  if (s_view_mode == ui::radar::ViewMode::kDetail) {
    // Just close detail view - don't render here to avoid blocking touch.
    // The main loop will detect the mode change and render the next frame.
    s_view_mode = ui::radar::ViewMode::kRadar;
    s_detail_opened_ms = 0;
    return true;  // Consumed: don't try to select another aircraft
  }

  if (s_view_mode == ui::radar::ViewMode::kBriefing) {
    s_view_mode = ui::radar::ViewMode::kRadar;
    // Always land on the radar screen (not clock) when closing the briefing,
    // even if a clock screen was showing beforehand via swipe navigation.
    radar::setSwipeDisplayOverride(radar::DisplayMode::kRadar);
    radarDisplayDraw();
    return true;
  }

  if (s_view_mode == ui::radar::ViewMode::kLocationPicker) {
    const auto* locations = services::location::savedLocations();
    uint8_t valid_slots[services::location::kMaxSavedLocations];
    const uint8_t valid_count = collectValidLocationSlots(locations, valid_slots);
    if (valid_count > 0 && y >= kLocationRowTop) {
      const int row_height = locationRowHeight(valid_count);
      const int index = (y - kLocationRowTop) / row_height;
      if (index >= 0 && index < static_cast<int>(valid_count)) {
        const uint8_t slot = valid_slots[index];
        services::location::setActiveLocation(slot);
        services::runway_cache::requestSlot(slot, true);
        radarDisplayShowLocationNameOverlay(locations[slot].name);
      }
    }
    s_view_mode = ui::radar::ViewMode::kRadar;
    // Always land on the radar screen (not clock), so the location name
    // banner is visible even if a clock screen was showing beforehand.
    radar::setSwipeDisplayOverride(radar::DisplayMode::kRadar);
    radarDisplayDraw();
    return true;
  }
  
  if (s_view_mode == ui::radar::ViewMode::kSettings) {
    // Settings page touch handling
    const int cx = radar::kCenterX;
    const int cy = radar::kCenterY;
    
    // Check if tapped near center (to exit)
    const int dx = x - cx;
    const int dy = y - cy;
    const int dist_sq = dx * dx + dy * dy;
    if (dist_sq < (30 * 30)) {
      // Exit settings page
      s_view_mode = ui::radar::ViewMode::kRadar;
      radarDisplayDraw();
      return true;
    }
    
    // Upper left: toggle night mode
    if (x < cx && y < cy) {
      radar::saveNightModeFromPortal(
        radar::nightModeEnabled() ? "off" : "on",
        radar::nightModeStart(),
        radar::nightModeEnd()
      );
      return true;
    }
    
    // Upper right: cycle display mode
    if (x >= cx && y < cy) {
      ui::radar::DisplayMode current = radar::displayMode();
      ui::radar::DisplayMode next = ui::radar::DisplayMode::kAuto;
      if (current == ui::radar::DisplayMode::kAuto) {
        next = ui::radar::DisplayMode::kClock;
      } else if (current == ui::radar::DisplayMode::kClock) {
        next = ui::radar::DisplayMode::kRadar;
      }
      radar::setDisplayMode(next);
      return true;
    }
    
    // Lower left: toggle alarm
    if (x < cx && y >= cy) {
      radar::saveAlarmFromPortal(
        radar::alarmEnabled() ? "off" : "on",
        radar::alarmTime()
      );
      return true;
    }
    
    // Lower right: info (no action)
    return true;
  }

  // Don't try to select aircraft if the clock is currently visible (night mode or clock-only mode)
  if (radarDisplayIsClockVisible()) {
    if (radar::effectiveClockStyle() == radar::ClockStyle::kFlip &&
        !radar::isAlarmActive()) {
      const uint32_t now = static_cast<uint32_t>(millis());
      if (!s_flip_slot_active || now - s_flip_slot_started_ms >= radar::kFlipSlotTotalMs) {
        s_flip_slot_started_ms = now;
        s_flip_slot_active = true;
      }
      return true;
    }
    if (radar::clockDigitalModeEnabled() && services::weather::hasForecast()) {
      s_clock_weather_page =
          (s_clock_weather_page == ClockWeatherPage::kNow)
              ? ClockWeatherPage::kForecast
              : ClockWeatherPage::kNow;
      return true;
    }
    return false;
  }

  services::adsb::Aircraft selected{};
  if (!findAircraftAtPoint(x, y, &selected)) {
    return false;
  }

  s_selected_aircraft = selected;
  s_view_mode = ui::radar::ViewMode::kDetail;
  s_detail_opened_ms = millis();
  drawAircraftDetail();
  return true;
}

bool radarDisplayTick() {
  static bool s_briefing_metar_was_pending = false;
  if (s_view_mode == ui::radar::ViewMode::kBriefing) {
    const bool pending = services::weather::briefingMetarPending();
    const bool finished = s_briefing_metar_was_pending && !pending;
    s_briefing_metar_was_pending = pending;
    if (finished) {
      drawAirportBriefing();
      return true;
    }
    return false;
  }
  s_briefing_metar_was_pending = false;
  if (s_view_mode != ui::radar::ViewMode::kDetail || s_detail_opened_ms == 0) {
    return false;
  }
  if (millis() - s_detail_opened_ms < kDetailAutoCloseMs) {
    return false;
  }

  radarDisplayDraw();
  return true;
}

void radarDisplayTickSecondMarker() {
  static long s_muted_ring_last_minute = -1;

  if (metarDisplayShouldRender()) {
    s_prev_second_valid = false;
    s_last_sweep_step_ms = 0;
    s_last_sweep_local_sec = static_cast<time_t>(-1);
    s_muted_ring_last_minute = -1;
    return;
  }

  if (s_view_mode != ui::radar::ViewMode::kRadar || s_show_clock_mode ||
      radar::clockOnlyModeEnabled()) {
    s_prev_second_valid = false;
    s_last_sweep_step_ms = 0;
    s_last_sweep_local_sec = static_cast<time_t>(-1);
    s_muted_ring_last_minute = -1;
    return;
  }
  if (!timeSync_isSynced()) {
    s_last_sweep_step_ms = 0;
    s_last_sweep_local_sec = static_cast<time_t>(-1);
    s_muted_ring_last_minute = -1;
    return;
  }

  const uint64_t utc_ms = timeSync_getUnixTimeMs();
  const time_t local_sec =
      tzCalc_getLocalTimeFromCache(static_cast<time_t>(utc_ms / 1000ULL));
  float second_of_minute = static_cast<float>((local_sec % 60 + 60) % 60);

  if (radar::radarSweepEnabled()) {
    constexpr unsigned long kRadarSweepFrameIntervalMs = 33;
    const unsigned long now_ms = millis();
    if (s_last_sweep_step_ms != 0 &&
        static_cast<unsigned long>(now_ms - s_last_sweep_step_ms) <
            kRadarSweepFrameIntervalMs) {
      return;
    }
    s_last_sweep_step_ms = now_ms;
    second_of_minute += static_cast<float>(utc_ms % 1000ULL) / 1000.0f;
  } else {
    if (local_sec == s_last_sweep_local_sec) {
      return;
    }
    s_last_sweep_local_sec = local_sec;
  }

  const float sweep_deg = second_of_minute * 6.0f;

  const bool muted_alarm_active =
      radar::alarmEnabled() && radar::isAlarmActive() && radar::isAlarmMuted();
  if (muted_alarm_active) {
    constexpr float kPi = 3.14159265359f;
    const uint16_t gold = tft.color565(255, 165, 0);
    const int ring_r = radar::kGridOuterRadius;
    const int ring_thickness =
        std::max(1, static_cast<int>(radar::kGridStrokeHalfWidth * 2.0f));
    const long minute_index = static_cast<long>(local_sec / 60);
    const bool erase_phase = (minute_index % 2L) == 0L;

    auto drawRingFull = [&](uint16_t color) {
      for (int t = 0; t < ring_thickness && (ring_r - t) > 0; ++t) {
        tft.drawCircle(radar::kCenterX, radar::kCenterY, ring_r - t, color);
      }
    };

    // Phase boundary reset so each pass starts from fully present/absent ring.
    if (s_muted_ring_last_minute != minute_index) {
      drawRingFull(erase_phase ? gold : radar::kColorBackground);
      s_muted_ring_last_minute = minute_index;
    }

    // Advance ring state at sweep cadence: erase during erase phase, redraw during draw phase.
    const float seg_span_deg = 4.0f;
    const float a0 = (sweep_deg - seg_span_deg * 0.5f - 90.0f) * kPi / 180.0f;
    const float a1 = (sweep_deg + seg_span_deg * 0.5f - 90.0f) * kPi / 180.0f;
    const uint16_t seg_color = erase_phase ? radar::kColorBackground : gold;
    for (int t = 0; t < ring_thickness && (ring_r - t) > 0; ++t) {
      const int rr = ring_r - t;
      const int x0 = radar::kCenterX + static_cast<int>(lroundf(cosf(a0) * rr));
      const int y0 = radar::kCenterY + static_cast<int>(lroundf(sinf(a0) * rr));
      const int x1 = radar::kCenterX + static_cast<int>(lroundf(cosf(a1) * rr));
      const int y1 = radar::kCenterY + static_cast<int>(lroundf(sinf(a1) * rr));
      tft.drawWideLine(x0, y0, x1, y1, 1.0f, seg_color);
    }
  } else {
    s_muted_ring_last_minute = -1;
  }

  int sx = 0;
  int sy = 0;
  edgeMarkerPos(radar::kCenterX, radar::kCenterY, radar::kGridOuterRadius,
                sweep_deg, &sx, &sy, false);

  if (s_prev_second_valid && sx == s_prev_second_x && sy == s_prev_second_y) {
    return;
  }

  updateSecondSweepLine(sx, sy);
}

void radarDisplayTickMutedClockRing() {
  static unsigned long s_last_clock_ring_step_ms = 0;

  if (!s_show_clock_mode || !radar::alarmEnabled() || !radar::isAlarmActive() ||
      !radar::isAlarmMuted()) {
    s_last_clock_ring_step_ms = 0;
    return;
  }

  if (!timeSync_isSynced()) {
    s_last_clock_ring_step_ms = 0;
    return;
  }

  const uint64_t utc_ms = timeSync_getUnixTimeMs();
  const time_t local_sec =
      tzCalc_getLocalTimeFromCache(static_cast<time_t>(utc_ms / 1000ULL));
  const float second_of_minute = static_cast<float>((local_sec % 60 + 60) % 60) +
                                 static_cast<float>(utc_ms % 1000ULL) / 1000.0f;
  const float sweep_deg = second_of_minute * 6.0f;

  constexpr unsigned long kClockMutedRingFrameIntervalMs = 33;
  const unsigned long now_ms = millis();
  if (s_last_clock_ring_step_ms != 0 &&
      static_cast<unsigned long>(now_ms - s_last_clock_ring_step_ms) <
          kClockMutedRingFrameIntervalMs) {
    return;
  }
  s_last_clock_ring_step_ms = now_ms;

  constexpr float kPi = 3.14159265359f;
  const uint16_t blue = config::kDisplayRgbOrder
                            ? tft.color565(40, 120, 220)
                            : tft.color565(220, 120, 40);

  const int ring_radius = std::min(radar::kGridOuterRadius + 4, radar::kCenterX - 2);
  const int ring_thickness = 3;

  auto drawMutedRing = [&](int ring_r) {
    constexpr float kStepDeg = 2.0f;
    const unsigned long minute_index = static_cast<unsigned long>(local_sec / 60);
    const bool erase_phase = (minute_index % 2UL) == 0UL;
    for (float deg = 0.0f; deg < 360.0f; deg += kStepDeg) {
      const float mid_deg = deg + (kStepDeg * 0.5f);
      const bool visible = erase_phase ? (mid_deg > sweep_deg) : (mid_deg <= sweep_deg);
      if (!visible) {
        continue;
      }

      const float a0 = (deg - 90.0f) * kPi / 180.0f;
      const float a1 = ((deg + kStepDeg) - 90.0f) * kPi / 180.0f;
      const int x0 = radar::kCenterX + static_cast<int>(lroundf(cosf(a0) * ring_r));
      const int y0 = radar::kCenterY + static_cast<int>(lroundf(sinf(a0) * ring_r));
      const int x1 = radar::kCenterX + static_cast<int>(lroundf(cosf(a1) * ring_r));
      const int y1 = radar::kCenterY + static_cast<int>(lroundf(sinf(a1) * ring_r));
      tft.drawWideLine(x0, y0, x1, y1, 1.0f, blue);
    }
  };

  drawMutedRing(ring_radius);
  for (int t = 1; t < ring_thickness && (ring_radius - t) > 0; ++t) {
    drawMutedRing(ring_radius - t);
  }
}

bool radarDisplayIsClockVisible() {
  return s_show_clock_mode;
}

void radarDisplayTriggerRangeFlash() {
  s_range_flash_until_ms = millis() + kRangeFlashMs;
}

void radarDisplayEnterSettings() {
  s_view_mode = ui::radar::ViewMode::kSettings;
  drawSettingsPage();
}

void radarDisplayExitSettings() {
  s_view_mode = ui::radar::ViewMode::kRadar;
  s_detail_opened_ms = 0;
  radarDisplayDraw();
}

void radarDisplayShowAirportBriefing() {
  s_view_mode = ui::radar::ViewMode::kBriefing;
  s_detail_opened_ms = 0;
  const uint8_t slot = services::location::activeLocationIndex();
  const auto* locations = services::location::savedLocations();
  if (slot < services::location::kMaxSavedLocations && locations[slot].valid) {
    services::weather::requestBriefingMetar(locations[slot].name);
  }
  drawAirportBriefing();
}

void radarDisplayShowLocationPicker() {
  s_view_mode = ui::radar::ViewMode::kLocationPicker;
  s_detail_opened_ms = 0;
  drawLocationPicker();
}

void radarDisplayShowLocationNameOverlay(const char* name) {
  strlcpy(s_location_overlay_name, name, sizeof(s_location_overlay_name));
  s_location_overlay_until_ms = millis() + kLocationOverlayMs;
}

radar::ViewMode radarDisplayGetViewMode() {
  return s_view_mode;
}

void radarDisplaySetEmergencyTestHex(const char* hex) {
  if (hex == nullptr || hex[0] == '\0') {
    s_emergency_test_hex[0] = '\0';
  } else {
    strncpy(s_emergency_test_hex, hex, sizeof(s_emergency_test_hex) - 1);
    s_emergency_test_hex[sizeof(s_emergency_test_hex) - 1] = '\0';
  }
}

const char* radarDisplayGetEmergencyTestHex() {
  return s_emergency_test_hex;
}

}  // namespace ui
