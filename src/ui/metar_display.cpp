#include "ui/metar_display.h"

#include <Arduino.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <ctime>

#include "config.h"
#include "data/large_airports.h"
#include "hardware/display.h"
#include "hardware/display_font.h"
#include "services/metar.h"
#include "services/radar_location.h"
#include "services/timezone_calc.h"
#include "services/weather.h"
#include "ui/radar_range.h"

namespace ui {

namespace {

constexpr int kCenter = config::kDisplayWidth / 2;
constexpr int kRoundRadius = (config::kDisplayWidth / 2) - 8;
constexpr int kTouchTop = 402;
constexpr int kTouchBottom = config::kDisplayHeight - 8;
constexpr unsigned long kClockRefreshMs = 30000;
constexpr uint32_t kStaleAfterSeconds = 15UL * 60UL;
constexpr float kPi = 3.14159265358979323846f;

bool s_state_initialized = false;
radar::DisplayMode s_last_mode = radar::DisplayMode::kAuto;
bool s_show_radar = false;
bool s_paused = false;
bool s_temporary_radar_active = false;
size_t s_airport_index = 0;
unsigned long s_phase_started_ms = 0;
unsigned long s_last_clock_draw_ms = 0;

float toRadians(float degrees) {
  return degrees * (kPi / 180.0f);
}

uint16_t flightCategoryColor(const char* category) {
  if (strcmp(category, "VFR") == 0) return tft.color565(54, 220, 110);
  if (strcmp(category, "MVFR") == 0) return tft.color565(70, 160, 255);
  if (strcmp(category, "IFR") == 0) return tft.color565(255, 75, 75);
  if (strcmp(category, "LIFR") == 0) return tft.color565(230, 75, 255);
  return tft.color565(185, 190, 195);
}

uint16_t color(uint8_t red, uint8_t green, uint8_t blue) {
  return tft.color565(red, green, blue);
}

struct ReportHealth {
  bool invalid_category = false;
  bool invalid_wind = false;
  bool invalid_clouds = false;
  bool invalid_visibility = false;
  bool invalid_altimeter = false;
  bool invalid_temperature = false;
  bool invalid_observation = false;
  bool stale = false;

  bool invalid() const {
    return invalid_category || invalid_wind || invalid_clouds ||
           invalid_visibility || invalid_altimeter || invalid_temperature ||
           invalid_observation;
  }
};

bool validCategory(const char* category) {
  return category[0] == '\0' || strcmp(category, "VFR") == 0 ||
         strcmp(category, "MVFR") == 0 || strcmp(category, "IFR") == 0 ||
         strcmp(category, "LIFR") == 0;
}

bool validWindDirection(const char* direction) {
  if (direction[0] == '\0' || strcmp(direction, "VRB") == 0) {
    return true;
  }
  char* end = nullptr;
  const long degrees = strtol(direction, &end, 10);
  return end != direction && end != nullptr && *end == '\0' &&
         degrees >= 0 && degrees <= 360;
}

bool validCloudText(const char* clouds) {
  for (const unsigned char* cursor =
           reinterpret_cast<const unsigned char*>(clouds);
       *cursor != '\0'; ++cursor) {
    if (!isupper(*cursor) && !isdigit(*cursor) && *cursor != ' ') {
      return false;
    }
  }
  return true;
}

bool validVisibilityText(const char* visibility) {
  if (strcmp(visibility, "M") == 0) {
    return false;
  }
  for (const unsigned char* cursor =
           reinterpret_cast<const unsigned char*>(visibility);
       *cursor != '\0'; ++cursor) {
    const unsigned char value = static_cast<unsigned char>(toupper(*cursor));
    if (!isdigit(value) && value != '/' && value != '.' && value != '+' &&
        value != '<' && value != '>' && value != '-' && value != ' ' &&
        value != 'M' && value != 'S' && value != 'P') {
      return false;
    }
  }
  return true;
}

bool inRange(bool present, float value, float minimum, float maximum) {
  return !present ||
         (std::isfinite(value) && value >= minimum && value <= maximum);
}

ReportHealth assessReport(const services::metar::Report& report,
                          time_t current_time) {
  ReportHealth health;
  health.invalid_category = !validCategory(report.category);
  health.invalid_wind =
      report.invalid_wind_data || !validWindDirection(report.wind_direction) ||
      !inRange(report.has_wind_speed, report.wind_speed_kt, 0.0f, 300.0f) ||
      !inRange(report.has_wind_gust, report.wind_gust_kt, 0.0f, 350.0f) ||
      (report.has_wind_gust && report.has_wind_speed &&
       report.wind_gust_kt < report.wind_speed_kt);
  health.invalid_clouds = !validCloudText(report.clouds);
  health.invalid_visibility = report.invalid_visibility_data ||
                              !validVisibilityText(report.visibility);
  health.invalid_altimeter =
      report.invalid_altimeter_data ||
      !inRange(report.has_altimeter, report.altimeter_hpa, 800.0f, 1100.0f);
  health.invalid_temperature = report.invalid_temperature_data ||
      !inRange(report.has_temperature, report.temperature_c, -100.0f, 60.0f) ||
      !inRange(report.has_dewpoint, report.dewpoint_c, -100.0f, 60.0f);

  constexpr uint32_t kEarliestObservation = 946684800UL;
  constexpr time_t kClockValidAfter = 1577836800;
  const bool clock_valid = current_time >= kClockValidAfter;
  health.invalid_observation =
      report.observed_unix < kEarliestObservation ||
      (clock_valid &&
       static_cast<uint64_t>(report.observed_unix) >
           static_cast<uint64_t>(current_time) + 300ULL);
  if (!health.invalid_observation && clock_valid &&
      static_cast<uint64_t>(current_time) > report.observed_unix) {
    health.stale =
        static_cast<uint64_t>(current_time) - report.observed_unix >
        kStaleAfterSeconds;
  }
  return health;
}

int safeTextWidthAt(int y) {
  const int dy = y - kCenter;
  const float radius = static_cast<float>(kRoundRadius);
  const float inside = std::max(0.0f, radius * radius -
                                        static_cast<float>(dy * dy));
  return static_cast<int>(2.0f * sqrtf(inside)) - 24;
}

int enDashWidth() {
  return std::max(1, tft.textWidth("M") / 2);
}

void drawCentered(const char* text, int y, float size, uint16_t foreground,
                  int safe_width = -1, int center_x = kCenter) {
  if (text == nullptr || text[0] == '\0') {
    return;
  }
  tft.setTextDatum(textdatum_t::middle_center);
  tft.setTextColor(foreground, TFT_BLACK);
  tft.setTextSize(size);
  const int width = safe_width >= 0 ? safe_width : safeTextWidthAt(y);
  while (size > 0.62f && tft.textWidth(text) > width) {
    size -= 0.08f;
    tft.setTextSize(size);
  }
  if (tft.textWidth(text) > width) {
    char clipped[128];
    strlcpy(clipped, text, sizeof(clipped));
    size_t keep = strlen(clipped);
    while (keep > 0) {
      const size_t suffix_length = std::min(keep, static_cast<size_t>(3));
      const size_t prefix_length = keep - suffix_length;
      memcpy(clipped + prefix_length, "...", suffix_length);
      clipped[keep] = '\0';
      if (tft.textWidth(clipped) <= width) {
        break;
      }
      --keep;
    }
    if (keep == 0) {
      return;
    }
    tft.drawString(clipped, center_x, y);
    return;
  }
  tft.drawString(text, center_x, y);
}

void drawLabeledValue(const char* label, const char* value, int y, float size,
                      uint16_t label_color, uint16_t value_color,
                      int safe_width = -1, int center_x = kCenter) {
  if (label == nullptr || value == nullptr) {
    return;
  }
  const int width =
      safe_width >= 0 ? safe_width : safeTextWidthAt(y);
  char full_value[64];
  char shown_value[64];
  strlcpy(full_value, value, sizeof(full_value));
  strlcpy(shown_value, full_value, sizeof(shown_value));

  tft.setTextDatum(textdatum_t::middle_left);
  auto line_width = [&](float text_size) {
    tft.setTextSize(text_size);
    const int space_width = tft.textWidth(" ");
    const int dash_width = enDashWidth();
    return tft.textWidth(label) + space_width + dash_width + space_width +
           tft.textWidth(shown_value);
  };
  while (size > 0.62f && line_width(size) > width) {
    size = std::max(0.62f, size - 0.08f);
  }

  size_t keep = strlen(full_value);
  while (line_width(size) > width && keep > 0) {
    const size_t suffix_length = std::min(keep, static_cast<size_t>(3));
    const size_t prefix_length = keep - suffix_length;
    memcpy(shown_value, full_value, prefix_length);
    memcpy(shown_value + prefix_length, "...", suffix_length);
    shown_value[keep] = '\0';
    --keep;
  }

  tft.setTextSize(size);
  const int space_width = tft.textWidth(" ");
  const int dash_width = enDashWidth();
  const int label_width = tft.textWidth(label);
  const int value_width = tft.textWidth(shown_value);
  const int total_width =
      label_width + space_width + dash_width + space_width + value_width;
  int x = center_x - total_width / 2;
  tft.setTextColor(label_color, TFT_BLACK);
  tft.drawString(label, x, y);
  x += label_width + space_width;
  tft.drawWideLine(x, y, x + dash_width, y,
                   std::max(1.0f, size * 0.45f), color(190, 195, 205));
  x += dash_width + space_width;
  tft.setTextColor(value_color, TFT_BLACK);
  tft.drawString(shown_value, x, y);
}

void drawCategoryBanner(const char* ident, const char* category, int y,
                        bool invalid_category) {
  const bool known_category =
      strcmp(category, "VFR") == 0 || strcmp(category, "MVFR") == 0 ||
      strcmp(category, "IFR") == 0 || strcmp(category, "LIFR") == 0;
  const uint16_t background =
      invalid_category ? color(255, 75, 75)
                       : known_category ? flightCategoryColor(category)
                                        : color(90, 100, 115);
  const uint16_t foreground =
      known_category || invalid_category ? color(0, 0, 0) : TFT_WHITE;

  tft.setTextDatum(textdatum_t::middle_left);
  float size = 2.7f;
  auto line_width = [&](float text_size) {
    tft.setTextSize(text_size);
    const int space_width = tft.textWidth(" ");
    const int dash_width = enDashWidth();
    return tft.textWidth(ident) + space_width + dash_width + space_width +
           tft.textWidth(category);
  };
  int height = 0;
  int safe_width = 0;
  while (true) {
    tft.setTextSize(size);
    height = tft.fontHeight() + 20;
    safe_width =
        std::min(safeTextWidthAt(y - height / 2),
                 safeTextWidthAt(y + height / 2)) -
        12;
    if (line_width(size) + 24 <= safe_width || size <= 1.0f) {
      break;
    }
    size = std::max(1.0f, size - 0.08f);
  }

  const int space_width = tft.textWidth(" ");
  const int dash_width = enDashWidth();
  const int ident_width = tft.textWidth(ident);
  const int category_width = tft.textWidth(category);
  const int text_width =
      ident_width + space_width + dash_width + space_width + category_width;
  const int box_width = text_width + 24;
  const int x = kCenter - box_width / 2;
  const int top = y - height / 2;
  tft.fillRoundRect(x, top, box_width, height, height / 2, background);

  int text_x = x + 12;
  tft.setTextSize(size);
  tft.setTextColor(foreground, background);
  tft.drawString(ident, text_x, y);
  text_x += ident_width + space_width;
  tft.drawWideLine(text_x, y, text_x + dash_width, y,
                   std::max(1.0f, size * 0.45f), foreground);
  text_x += dash_width + space_width;
  tft.drawString(category, text_x, y);
}

void drawWrapped(const char* text, int y, float size, uint16_t foreground,
                 size_t max_chars, size_t max_lines) {
  if (text == nullptr || text[0] == '\0') {
    return;
  }
  char line[52];
  const char* cursor = text;
  size_t lines = 0;
  while (*cursor != '\0' && lines < max_lines) {
    while (*cursor == ' ') ++cursor;
    size_t take = 0;
    while (cursor[take] != '\0' && take < max_chars) {
      if (cursor[take] == ' ' && take > 0) {
        size_t next_word = take + 1;
        while (cursor[next_word] == ' ') ++next_word;
        size_t word_length = 0;
        while (cursor[next_word + word_length] != '\0' &&
               cursor[next_word + word_length] != ' ') {
          ++word_length;
        }
        if (next_word + word_length > max_chars) break;
      }
      ++take;
    }
    if (take == 0) {
      while (cursor[take] != '\0' && cursor[take] != ' ') ++take;
    }
    const size_t copied = std::min(take, sizeof(line) - 1);
    memcpy(line, cursor, copied);
    line[copied] = '\0';
    drawCentered(line, y + static_cast<int>(lines) * 24, size, foreground);
    cursor += take;
    ++lines;
  }
  if (*cursor != '\0' && lines > 0) {
    const int last_y = y + static_cast<int>(lines - 1) * 13;
    tft.setTextDatum(textdatum_t::middle_center);
    tft.setTextColor(foreground, TFT_BLACK);
    tft.setTextSize(size);
    tft.drawString("...", kCenter, last_y + 10);
  }
}

bool formatAirportTime(uint32_t utc_seconds, double latitude, double longitude,
                       char* result, size_t result_length) {
  if (utc_seconds < 315532800UL || utc_seconds > 4102444800UL ||
      result == nullptr || result_length == 0) {
    return false;
  }
  const time_t local_seconds = tzCalc_getLocalTime(
      static_cast<time_t>(utc_seconds), latitude, longitude);
  struct tm local_time {};
  if (gmtime_r(&local_seconds, &local_time) == nullptr) {
    return false;
  }
  const int hour_12 = (local_time.tm_hour % 12) == 0 ? 12 : local_time.tm_hour % 12;
  snprintf(result, result_length, "%d:%02d%s", hour_12, local_time.tm_min,
           local_time.tm_hour >= 12 ? "PM" : "AM");
  return true;
}

int runwayNumber(float heading) {
  int number = static_cast<int>(lroundf(heading / 10.0f));
  if (number <= 0) number += 36;
  if (number > 36) number -= 36;
  return number;
}

bool runwayList(const services::metar::Report& report, char* result,
                size_t result_length) {
  if (report.ident[0] == '\0' || result == nullptr || result_length == 0) {
    return false;
  }
  struct RunwayPair {
    int first;
    int second;
    uint16_t length_m;
  };
  RunwayPair pairs[8] = {};
  size_t pair_count = 0;

  for (size_t airport_idx = 0; airport_idx < data::large_airports::kAirportCount;
       ++airport_idx) {
    if (strcmp(data::large_airports::kAirports[airport_idx].ident,
               report.ident) != 0) {
      continue;
    }
    for (size_t i = 0; i < data::large_airports::kRunwayCount; ++i) {
      const auto& runway = data::large_airports::kRunways[i];
      if (runway.airport_idx != airport_idx) continue;
      const double lat1 = runway.le_lat_e7 / 1e7;
      const double lon1 = runway.le_lon_e7 / 1e7;
      const double lat2 = runway.he_lat_e7 / 1e7;
      const double lon2 = runway.he_lon_e7 / 1e7;
      const float y = sinf(toRadians(static_cast<float>(lon2 - lon1))) *
                      cosf(toRadians(static_cast<float>(lat2)));
      const float x = cosf(toRadians(static_cast<float>(lat1))) *
                          sinf(toRadians(static_cast<float>(lat2))) -
                      sinf(toRadians(static_cast<float>(lat1))) *
                          cosf(toRadians(static_cast<float>(lat2))) *
                          cosf(toRadians(static_cast<float>(lon2 - lon1)));
      const float heading = fmodf(atan2f(y, x) * 180.0f / kPi + 360.0f, 360.0f);
      const int first = runwayNumber(heading);
      const int second = runwayNumber(fmodf(heading + 180.0f, 360.0f));
      const int low = std::min(first, second);
      const int high = std::max(first, second);
      size_t existing = 0;
      while (existing < pair_count &&
             (pairs[existing].first != low || pairs[existing].second != high)) {
        ++existing;
      }
      if (existing < pair_count) {
        pairs[existing].length_m =
            std::max(pairs[existing].length_m, runway.length_m);
      } else if (pair_count < sizeof(pairs) / sizeof(pairs[0])) {
        pairs[pair_count++] = {low, high, runway.length_m};
      } else {
        size_t shortest = 0;
        for (size_t p = 1; p < pair_count; ++p) {
          if (pairs[p].length_m < pairs[shortest].length_m) shortest = p;
        }
        if (runway.length_m > pairs[shortest].length_m) {
          pairs[shortest] = {low, high, runway.length_m};
        }
      }
    }
    if (pair_count == 0) {
      return false;
    }
    for (size_t i = 0; i < pair_count; ++i) {
      for (size_t j = i + 1; j < pair_count; ++j) {
        if (pairs[j].length_m > pairs[i].length_m) {
          std::swap(pairs[i], pairs[j]);
        }
      }
    }
    size_t used = 0;
    const size_t shown = std::min(pair_count, static_cast<size_t>(3));
    for (size_t i = 0; i < shown; ++i) {
      const int written =         snprintf(result + used, result_length - used, "%s%02d/%02d",
                 i == 0 ? "" : " ", pairs[i].first, pairs[i].second);
      if (written < 0 || static_cast<size_t>(written) >= result_length - used) {
        break;
      }
      used += static_cast<size_t>(written);
    }
    if (used > 0) {
      snprintf(result + used, result_length - used, " approx");
      return true;
    }
    return false;
  }
  return false;
}

void drawField(const char* label, const char* value, int y,
               uint16_t value_color) {
  drawLabeledValue(label, value, y, 1.6f, color(155, 180, 195),
                   value_color);
}

void resetForMode(radar::DisplayMode mode) {
  if (s_temporary_radar_active) {
    services::location::clearDisplayOverride();
  }
  s_state_initialized = true;
  s_last_mode = mode;
  s_airport_index = 0;
  s_paused = false;
  s_temporary_radar_active = false;
  s_phase_started_ms = millis();
  s_last_clock_draw_ms = 0;
  s_show_radar = (mode == radar::DisplayMode::kRadarMetar);
}

void ensureModeState(radar::DisplayMode mode) {
  if (!s_state_initialized || mode != s_last_mode) {
    resetForMode(mode);
  }
}

}  // namespace

bool metarDisplayShouldRender() {
  const radar::DisplayMode mode = radar::effectiveDisplayMode();
  ensureModeState(mode);
  if (mode != radar::DisplayMode::kMetar &&
      mode != radar::DisplayMode::kRadarMetar) {
    return false;
  }
  return !s_show_radar;
}

void metarDisplayDraw() {
  const radar::DisplayMode mode = radar::effectiveDisplayMode();
  ensureModeState(mode);
  displayFontEnsureLoaded(tft);
  tft.fillScreen(TFT_BLACK);

  const size_t airport_count = services::metar::selectedAirportCount();
  bool radar_available = false;
  if (airport_count == 0) {
    drawCentered("METAR DISPLAY", 110, 1.7f, color(120, 220, 255));
    drawCentered("No airports selected", 175, 1.3f, color(255, 220, 160));
    drawCentered("Open the METAR page to", 208, 1.2f, color(220, 225, 230));
    drawCentered("configure nearby airports", 228, 1.2f, color(220, 225, 230));
    drawCentered("TAP MENU BELOW", 270, 1.0f, color(140, 180, 200));
  } else {
    s_airport_index %= airport_count;
    services::metar::Report report;
    const bool has_report =
        services::metar::copyReport(s_airport_index, &report) &&
        report.raw[0] != '\0';
    const ReportHealth health =
        has_report ? assessReport(report, time(nullptr)) : ReportHealth{};
    radar_available = has_report && report.has_location;
    char ident[5] = "";
    services::metar::selectedAirport(s_airport_index, ident, sizeof(ident));
    if (!has_report || report.ident[0] == '\0') {
      strlcpy(report.ident, ident, sizeof(report.ident));
    }

    const char* category =
        health.invalid_category ? "INVALID"
                                : report.category[0] ? report.category
                                                     : "UNKNOWN";
    drawCategoryBanner(report.ident, category, 57, health.invalid_category);
    drawWrapped(report.name, 103, 1.6f, color(195, 205, 215), 32, 2);

    if (!has_report) {
      drawCentered("NO CURRENT REPORT", 167, 1.15f,
                   color(255, 205, 120));
      drawCentered(services::metar::refreshPending()
                       ? "METAR update in progress"
                       : "Waiting for METAR data",
                   205, 0.9f, color(220, 225, 230));
    } else {
      const uint16_t warning_color =
          health.invalid() ? color(255, 75, 75) : color(255, 170, 55);
      if (health.invalid() && health.stale) {
        drawCentered("INVALID + STALE >15 MIN", 154, 1.6f, warning_color);
      } else if (health.invalid()) {
        drawCentered("INVALID DATA", 154, 1.6f, warning_color);
      } else if (health.stale) {
        drawCentered("STALE >15 MIN", 154, 1.6f, warning_color);
      }

      char line[64];
      if (health.invalid_wind) {
        strlcpy(line, "INVALID", sizeof(line));
      } else if (!report.has_wind_speed) {
        strlcpy(line, "Unavailable", sizeof(line));
      } else if (report.wind_speed_kt <= 0) {
        strlcpy(line, "Calm", sizeof(line));
      } else if (report.wind_direction[0] == '\0' ||
                 strcmp(report.wind_direction, "VRB") == 0 ||
                 strcmp(report.wind_direction, "0") == 0) {
        snprintf(line, sizeof(line), "VRB/%.0f kt",
                 static_cast<double>(report.wind_speed_kt));
      } else if (report.has_wind_gust) {
        char* end = nullptr;
        const long direction = strtol(report.wind_direction, &end, 10);
        const char* direction_text =
            end != report.wind_direction && end != nullptr && *end == '\0' &&
                    direction >= 0 && direction <= 360
                ? nullptr
                : report.wind_direction;
        if (direction_text == nullptr) {
          snprintf(line, sizeof(line), "%03ld/%.0fG%.0f kt", direction,
                   static_cast<double>(report.wind_speed_kt),
                   static_cast<double>(report.wind_gust_kt));
        } else {
          snprintf(line, sizeof(line), "%s/%.0fG%.0f kt", direction_text,
                   static_cast<double>(report.wind_speed_kt),
                   static_cast<double>(report.wind_gust_kt));
        }
      } else {
        char* end = nullptr;
        const long direction = strtol(report.wind_direction, &end, 10);
        const char* direction_text =
            end != report.wind_direction && end != nullptr && *end == '\0' &&
                    direction >= 0 && direction <= 360
                ? nullptr
                : report.wind_direction;
        if (direction_text == nullptr) {
          snprintf(line, sizeof(line), "%03ld/%.0f kt", direction,
                   static_cast<double>(report.wind_speed_kt));
        } else {
          snprintf(line, sizeof(line), "%s/%.0f kt", direction_text,
                   static_cast<double>(report.wind_speed_kt));
        }
      }
      drawField("WIND", line, 179,
                health.invalid_wind ? color(255, 75, 75)
                                    : color(235, 240, 245));

      drawField("CLOUDS",
                health.invalid_clouds ? "INVALID"
                                      : report.clouds[0] ? report.clouds
                                                         : "Unavailable",
                203, health.invalid_clouds ? color(255, 75, 75)
                                           : color(205, 215, 225));
      if (health.invalid_visibility) {
        strlcpy(line, "INVALID", sizeof(line));
      } else {
        snprintf(line, sizeof(line), "%s SM",
                 report.visibility[0] ? report.visibility : "--");
      }
      drawField("VIS", line, 227,
                health.invalid_visibility ? color(255, 75, 75)
                                          : color(220, 230, 240));

      if (health.invalid_altimeter) {
        strlcpy(line, "INVALID", sizeof(line));
      } else if (report.has_altimeter) {
        snprintf(line, sizeof(line), "%.2f inHg",
                 static_cast<double>(report.altimeter_hpa * 0.029529983f));
      } else {
        strlcpy(line, "Unavailable", sizeof(line));
      }
      drawField("ALT", line, 251,
                health.invalid_altimeter ? color(255, 75, 75)
                                         : color(220, 230, 240));

      const bool celsius =
          services::weather::temperatureUnit() ==
          services::weather::TemperatureUnit::kCelsius;
      if (health.invalid_temperature) {
        strlcpy(line, "INVALID", sizeof(line));
      } else if (report.has_temperature && report.has_dewpoint) {
        const float scale = celsius ? 1.0f : 9.0f / 5.0f;
        const float offset = celsius ? 0.0f : 32.0f;
        snprintf(line, sizeof(line), "%.0f/%.0f%c",
                 static_cast<double>(report.temperature_c * scale + offset),
                 static_cast<double>(report.dewpoint_c * scale + offset),
                 celsius ? 'C' : 'F');
      } else {
        strlcpy(line, "Unavailable", sizeof(line));
      }
      drawField("TEMP/DEW", line, 275,
                health.invalid_temperature ? color(255, 75, 75)
                                           : color(220, 230, 240));

      drawField("WX",
                report.weather[0] ? report.weather : "None reported", 299,
                report.weather[0] ? color(255, 215, 70)
                                  : color(175, 185, 195));

      char runways[48];
      const bool has_runways = runwayList(report, runways, sizeof(runways));
      drawField("RUNWAYS", has_runways ? runways : "Unavailable", 323,
                has_runways ? color(120, 220, 110)
                            : color(175, 185, 195));

      char local_time[16] = "--";
      char observation_time[16] = "--";
      if (health.invalid_observation) {
        strlcpy(observation_time, "INVALID", sizeof(observation_time));
      } else if (report.has_location) {
        formatAirportTime(static_cast<uint32_t>(time(nullptr)),
                          report.latitude_deg, report.longitude_deg, local_time,
                          sizeof(local_time));
        formatAirportTime(report.observed_unix, report.latitude_deg,
                          report.longitude_deg, observation_time,
                          sizeof(observation_time));
      }
      drawLabeledValue("LOCAL", local_time, 356, 1.6f,
                       color(155, 180, 195), color(205, 215, 225));
      drawLabeledValue("OBS", observation_time, 381, 1.6f,
                       color(155, 180, 195),
                       health.invalid_observation ? color(255, 75, 75)
                                                  : color(205, 215, 225));
    }
  }

  const uint16_t hint = color(125, 165, 185);
  drawCentered(s_paused ? "PLAY" : "PAUSE", 413, 1.25f, hint, 75, 145);
  drawCentered("NEXT", 413, 1.25f, hint, 65, 205);
  if (radar_available) {
    drawCentered("RADAR", 413, 1.25f, hint, 75, 270);
  }
  drawCentered("MENU", 413, 1.25f, hint, 75, 335);
  tft.setTextDatum(textdatum_t::top_left);
}

bool metarDisplayTick() {
  const radar::DisplayMode mode = radar::effectiveDisplayMode();
  ensureModeState(mode);
  if (mode != radar::DisplayMode::kMetar &&
      mode != radar::DisplayMode::kRadarMetar) {
    return false;
  }
  const unsigned long now = millis();
  if (s_temporary_radar_active) {
    if (now - s_phase_started_ms >=
        static_cast<unsigned long>(services::metar::radarDwellSeconds()) *
            1000UL) {
      services::location::clearDisplayOverride();
      s_temporary_radar_active = false;
      s_show_radar = false;
      s_phase_started_ms = now;
      s_last_clock_draw_ms = 0;
      return true;
    }
    return false;
  }
  if (!s_paused) {
    const unsigned long elapsed = now - s_phase_started_ms;
    if (s_show_radar &&
        elapsed >= static_cast<unsigned long>(services::metar::radarDwellSeconds()) *
                       1000UL) {
      s_show_radar = false;
      s_phase_started_ms = now;
      s_last_clock_draw_ms = 0;
      return true;
    }
    if (!s_show_radar &&
        elapsed >= static_cast<unsigned long>(services::metar::metarDwellSeconds()) *
                       1000UL) {
      const size_t count = services::metar::selectedAirportCount();
      if (count > 0) {
        s_airport_index = (s_airport_index + 1) % count;
      }
      s_show_radar = (mode == radar::DisplayMode::kRadarMetar);
      s_phase_started_ms = now;
      s_last_clock_draw_ms = 0;
      return true;
    }
  }
  if (!s_show_radar && now - s_last_clock_draw_ms >= kClockRefreshMs) {
    s_last_clock_draw_ms = now;
    return true;
  }
  return false;
}

MetarTouchAction metarDisplayHandleTouch(int x, int y) {
  const radar::DisplayMode mode = radar::effectiveDisplayMode();
  ensureModeState(mode);
  if (mode != radar::DisplayMode::kMetar &&
      mode != radar::DisplayMode::kRadarMetar) {
    return MetarTouchAction::kIgnored;
  }
  if (s_show_radar) {
    return MetarTouchAction::kIgnored;
  }
  if (y < kTouchTop || y > kTouchBottom || x < 90 ||
      x > config::kDisplayWidth - 90) {
    return MetarTouchAction::kHandled;
  }

  if (x < 180) {
    s_paused = !s_paused;
    s_phase_started_ms = millis();
    return MetarTouchAction::kHandled;
  }
  if (x < 245) {
    const size_t count = services::metar::selectedAirportCount();
    if (count > 0) {
      s_airport_index = (s_airport_index + 1) % count;
    }
    s_paused = false;
    s_show_radar = false;
    s_phase_started_ms = millis();
    return MetarTouchAction::kHandled;
  }
  if (x < 310) {
    services::metar::Report report;
    if (!services::metar::copyReport(s_airport_index, &report) ||
        !report.has_location || report.raw[0] == '\0') {
      return MetarTouchAction::kHandled;
    }
    const services::location::DisplayCenter current_center =
        services::location::displayCenter();
    const int32_t elevation_ft =
        report.has_elevation ? report.elevation_ft : current_center.elev_ft;
    if (!services::location::setDisplayOverride(
            report.latitude_deg, report.longitude_deg, elevation_ft,
            report.ident)) {
      return MetarTouchAction::kHandled;
    }
    s_show_radar = true;
    s_temporary_radar_active = true;
    s_phase_started_ms = millis();
    s_last_clock_draw_ms = 0;
    return MetarTouchAction::kShowRadar;
  }
  return MetarTouchAction::kOpenModeMenu;
}

}  // namespace ui
