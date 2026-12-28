#include "services/web_portal.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <Update.h>
#include <WebServer.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <esp_freertos_hooks.h>
#include <esp_heap_caps.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <esp_core_dump.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <driver/adc.h>
#include <esp_adc_cal.h>
#include <mbedtls/sha256.h>
#include <Wire.h>

#include <cmath>
#include <cstdio>
#include <cctype>
#include <cstring>
#include <ctime>
#include <limits>
#include <vector>

#include "config.h"
#include "data/large_airports.h"
#include "hardware/lgfx_config.hpp"
#include "services/adsb_client.h"
#include "services/flight_history.h"
#include "services/metar.h"
#include "services/nearby_airports.h"
#include "services/persistent_storage.h"
#include "services/radar_location.h"
#include "services/reboot_log.h"
#include "services/runway_cache.h"
#include "services/weather.h"
#include "services/wifi_setup.h"
#include "ui/flip_clock_color.h"
#include "ui/radar_display.h"
#include "ui/radar_range.h"
#include "services/timezone_calc.h"

#if !defined(CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH) || \
    !CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH || \
    !defined(CONFIG_ESP_COREDUMP_DATA_FORMAT_ELF) || \
    !CONFIG_ESP_COREDUMP_DATA_FORMAT_ELF
#error "Plane Radar requires flash-backed ELF core dumps for reboot diagnostics"
#endif

#ifndef PLANE_RADAR_VERSION
#define PLANE_RADAR_VERSION "dev"
#endif

#ifndef PLANE_RADAR_REPO_DATE
#define PLANE_RADAR_REPO_DATE __DATE__
#endif

namespace services::web {

namespace {

WebServer s_server(80);

bool s_mounted = false;
bool s_active = false;
bool s_routes_registered = false;
bool s_cpu_hooks_registered = false;
bool s_ota_upload_in_progress = false;
bool s_ota_upload_success = false;
size_t s_ota_upload_bytes = 0;
String s_ota_upload_error;
String s_ota_upload_expected_sha256;
mbedtls_sha256_context s_ota_upload_sha_ctx;
bool s_ota_upload_sha_active = false;
bool s_ota_upload_header_checked = false;

// Separate filesystem-only OTA upload (plain littlefs.bin — never a merged image).
bool s_fs_upload_in_progress = false;
bool s_fs_upload_success = false;
size_t s_fs_upload_bytes = 0;
String s_fs_upload_error;
bool s_fs_upload_route_cache_backup_staged = false;
portMUX_TYPE s_ota_status_mux = portMUX_INITIALIZER_UNLOCKED;
services::web::OtaUpdateStatus s_ota_status = {};
bool s_ota_install_in_progress = false;

constexpr const char* kOtaGitHubLatestReleaseApi =
  "https://api.github.com/repos/tbirdrv/ESP-32-Plane-Radar_2.1_Touch_METAR/releases/latest";
constexpr const char* kOtaBoardToken = "s3touch";
constexpr const char* kLittleFsPartitionLabel = "spiffs";
constexpr char kOtaPrefsNamespace[] = "ota";
constexpr char kOtaSkippedVersionKey[] = "skip_tag";
constexpr char kRoutePersistentPath[] = "/route_dd_cache.csv";
constexpr char kAdsbPrefsNamespace[] = "adsb";
constexpr char kRouteCacheBackupKey[] = "routebak";
constexpr size_t kRouteCacheBackupMaxBytes = 32768;

constexpr size_t kCpuHistorySize = 60;
constexpr uint64_t kCpuMinSampleWindowUs = 500000;
constexpr uint64_t kIdleDeltaCapUs = 250;

portMUX_TYPE s_cpu_mux = portMUX_INITIALIZER_UNLOCKED;
volatile uint64_t s_idle_accum_us[2] = {0, 0};
volatile uint64_t s_idle_last_us[2] = {0, 0};

uint8_t s_cpu_core0_now = 0;
uint8_t s_cpu_core1_now = 0;
uint8_t s_cpu_total_now = 0;
uint8_t s_cpu_core0_hist[kCpuHistorySize] = {0};
uint8_t s_cpu_core1_hist[kCpuHistorySize] = {0};
uint8_t s_cpu_total_hist[kCpuHistorySize] = {0};
size_t s_cpu_hist_head = 0;
size_t s_cpu_hist_count = 0;
uint64_t s_cpu_last_sample_us = 0;

bool cpuIdleHookCore0() {
  const uint64_t now_us = esp_timer_get_time();
  uint64_t delta_us = 0;

  portENTER_CRITICAL_ISR(&s_cpu_mux);
  const uint64_t last_us = s_idle_last_us[0];
  s_idle_last_us[0] = now_us;
  if (last_us > 0 && now_us > last_us) {
    delta_us = now_us - last_us;
    if (delta_us > kIdleDeltaCapUs) {
      delta_us = kIdleDeltaCapUs;
    }
    s_idle_accum_us[0] += delta_us;
  }
  portEXIT_CRITICAL_ISR(&s_cpu_mux);

  return false;
}

bool cpuIdleHookCore1() {
  const uint64_t now_us = esp_timer_get_time();
  uint64_t delta_us = 0;

  portENTER_CRITICAL_ISR(&s_cpu_mux);
  const uint64_t last_us = s_idle_last_us[1];
  s_idle_last_us[1] = now_us;
  if (last_us > 0 && now_us > last_us) {
    delta_us = now_us - last_us;
    if (delta_us > kIdleDeltaCapUs) {
      delta_us = kIdleDeltaCapUs;
    }
    s_idle_accum_us[1] += delta_us;
  }
  portEXIT_CRITICAL_ISR(&s_cpu_mux);

  return false;
}

void initCpuLoadMonitor() {
  if (s_cpu_hooks_registered) {
    return;
  }

  const bool core0_ok = (esp_register_freertos_idle_hook_for_cpu(cpuIdleHookCore0, 0) == ESP_OK);
  const bool core1_ok = (esp_register_freertos_idle_hook_for_cpu(cpuIdleHookCore1, 1) == ESP_OK);
  if (core0_ok && core1_ok) {
    s_cpu_hooks_registered = true;
    s_cpu_last_sample_us = esp_timer_get_time();
  }
}

void sampleCpuLoadIfNeeded() {
  if (!s_cpu_hooks_registered) {
    return;
  }

  const uint64_t now_us = esp_timer_get_time();
  if (s_cpu_last_sample_us == 0) {
    s_cpu_last_sample_us = now_us;
    return;
  }

  const uint64_t window_us = now_us - s_cpu_last_sample_us;
  if (window_us < kCpuMinSampleWindowUs) {
    return;
  }

  uint64_t idle0_us = 0;
  uint64_t idle1_us = 0;
  portENTER_CRITICAL(&s_cpu_mux);
  idle0_us = s_idle_accum_us[0];
  idle1_us = s_idle_accum_us[1];
  s_idle_accum_us[0] = 0;
  s_idle_accum_us[1] = 0;
  s_cpu_last_sample_us = now_us;
  portEXIT_CRITICAL(&s_cpu_mux);

  if (idle0_us > window_us) idle0_us = window_us;
  if (idle1_us > window_us) idle1_us = window_us;

  const uint8_t core0 = static_cast<uint8_t>(100 - ((idle0_us * 100) / window_us));
  const uint8_t core1 = static_cast<uint8_t>(100 - ((idle1_us * 100) / window_us));
  const uint8_t total = static_cast<uint8_t>((static_cast<uint16_t>(core0) + static_cast<uint16_t>(core1)) / 2);

  s_cpu_core0_now = core0;
  s_cpu_core1_now = core1;
  s_cpu_total_now = total;

  s_cpu_core0_hist[s_cpu_hist_head] = core0;
  s_cpu_core1_hist[s_cpu_hist_head] = core1;
  s_cpu_total_hist[s_cpu_hist_head] = total;
  s_cpu_hist_head = (s_cpu_hist_head + 1) % kCpuHistorySize;
  if (s_cpu_hist_count < kCpuHistorySize) {
    ++s_cpu_hist_count;
  }
}

void writeCpuLoadJson(JsonDocument& doc) {
  sampleCpuLoadIfNeeded();

  doc["cpu_load_total_percent"] = s_cpu_total_now;
  doc["cpu_load_core0_percent"] = s_cpu_core0_now;
  doc["cpu_load_core1_percent"] = s_cpu_core1_now;

  JsonObject cpu_hist = doc["cpu_history"].to<JsonObject>();
  JsonArray total_arr = cpu_hist["total"].to<JsonArray>();
  JsonArray core0_arr = cpu_hist["core0"].to<JsonArray>();
  JsonArray core1_arr = cpu_hist["core1"].to<JsonArray>();

  if (s_cpu_hist_count == 0) {
    return;
  }

  const size_t start = (s_cpu_hist_head + kCpuHistorySize - s_cpu_hist_count) % kCpuHistorySize;
  for (size_t i = 0; i < s_cpu_hist_count; ++i) {
    const size_t idx = (start + i) % kCpuHistorySize;
    total_arr.add(s_cpu_total_hist[idx]);
    core0_arr.add(s_cpu_core0_hist[idx]);
    core1_arr.add(s_cpu_core1_hist[idx]);
  }
}

const char* contentType(const char* path) {
  const size_t len = strlen(path);
  auto ends = [&](const char* ext) {
    const size_t el = strlen(ext);
    return len >= el && strcmp(path + len - el, ext) == 0;
  };
  if (ends(".html")) return "text/html";
  if (ends(".css")) return "text/css";
  if (ends(".js")) return "application/javascript";
  if (ends(".json")) return "application/json";
  return "text/plain";
}

void serveFile(const char* path) {
  services::PersistentStorageLock lock;
  if (!s_mounted || !LittleFS.exists(path)) {
    s_server.send(404, "text/plain", "Not found");
    return;
  }
  File f = LittleFS.open(path, "r");
  if (!f) {
    s_server.send(500, "text/plain", "Read error");
    return;
  }
  s_server.streamFile(f, contentType(path));
  f.close();
}

const char* checkboxArg(const JsonDocument& doc, const char* key) {
  return doc[key].as<bool>() ? "on" : "";
}

const char* stringArg(const JsonDocument& doc, const char* key) {
  return doc[key].as<const char*>();
}

bool namesEqualIgnoreCase(const char* a, const char* b) {
  if (a == nullptr || b == nullptr) {
    return false;
  }
  while (*a != '\0' && *b != '\0') {
    char ca = *a;
    char cb = *b;
    if (ca >= 'a' && ca <= 'z') {
      ca = static_cast<char>(ca - ('a' - 'A'));
    }
    if (cb >= 'a' && cb <= 'z') {
      cb = static_cast<char>(cb - ('a' - 'A'));
    }
    if (ca != cb) {
      return false;
    }
    ++a;
    ++b;
  }
  return *a == '\0' && *b == '\0';
}

void trimAsciiWhitespace(char* text) {
  if (text == nullptr) {
    return;
  }
  const size_t len = strlen(text);
  size_t start = 0;
  while (start < len && (text[start] == ' ' || text[start] == '\t')) {
    ++start;
  }

  size_t end = len;
  while (end > start && (text[end - 1] == ' ' || text[end - 1] == '\t')) {
    --end;
  }

  if (start > 0 || end < len) {
    const size_t new_len = end - start;
    memmove(text, text + start, new_len);
    text[new_len] = '\0';
  }
}

bool normalizeAirportIdentifier(const char* raw, char* identifier, size_t identifier_len) {
  if (raw == nullptr || identifier == nullptr || identifier_len < 5) {
    return false;
  }
  const size_t len = strlen(raw);
  if (len < 3 || len > 4) {
    return false;
  }

  for (size_t i = 0; i < len; ++i) {
    const char c = raw[i];
    if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
          (c >= '0' && c <= '9'))) {
      return false;
    }
    identifier[i] = static_cast<char>(toupper(static_cast<unsigned char>(c)));
  }
  identifier[len] = '\0';
  return true;
}

bool lookupAirportLocation(const char* identifier, double* lat, double* lon, int32_t* elev_ft) {
  if (identifier == nullptr || lat == nullptr || lon == nullptr || elev_ft == nullptr) {
    return false;
  }

  const auto lookupBundledCoords = [&]() {
    for (size_t i = 0; i < data::large_airports::kAirportCount; ++i) {
      const auto& airport = data::large_airports::kAirports[i];
      if (strcmp(airport.ident, identifier) == 0) {
        *lat = static_cast<double>(airport.lat_e7) / 1e7;
        *lon = static_cast<double>(airport.lon_e7) / 1e7;
        *elev_ft = 0;
        return true;
      }
    }
    return false;
  };

  if (WiFi.status() != WL_CONNECTED || ESP.getFreeHeap() < 30000) {
    return lookupBundledCoords();
  }

  services::PersistentStorageLock lock;
  WiFiClientSecure client;
  client.setInsecure();
  client.setTimeout(5000);
  HTTPClient http;
  const String url = String("https://aviationweather.gov/api/data/stationinfo?ids=") +
                     identifier + "&format=json";
  if (!http.begin(client, url)) {
    return lookupBundledCoords();
  }
  http.setConnectTimeout(3000);
  http.setTimeout(5000);
  const int status = http.GET();
  if (status != HTTP_CODE_OK) {
    http.end();
    return lookupBundledCoords();
  }

  JsonDocument doc;
  const DeserializationError error = deserializeJson(doc, http.getStream());
  http.end();
  if (error || !doc.is<JsonArray>() || doc.size() == 0) {
    return lookupBundledCoords();
  }

  const JsonObject station = doc[0].as<JsonObject>();
  if (!station["lat"].is<double>() || !station["lon"].is<double>()) {
    return lookupBundledCoords();
  }
  *lat = station["lat"].as<double>();
  *lon = station["lon"].as<double>();

  // aviationweather.gov reports "elev" in meters for METAR-capable stations
  // (e.g. KTDZ, KJFK) but already in feet for non-METAR fields (e.g. K1G0).
  bool is_metar_station = false;
  for (JsonVariant type : station["siteType"].as<JsonArray>()) {
    if (strcmp(type.as<const char*>(), "METAR") == 0) {
      is_metar_station = true;
      break;
    }
  }
  const double elev_raw = station["elev"] | 0.0;
  const double elev_ft_val = is_metar_station ? elev_raw * 3.28084 : elev_raw;
  *elev_ft = static_cast<int32_t>(lround(elev_ft_val));
  return true;
}

void upsertLocationByName(const char* location_name,
                          const char* lat_str,
                          const char* lon_str,
                          const char* elev_ft_str) {
  if (location_name == nullptr || location_name[0] == '\0') {
    return;
  }

  char name_buf[13];
  strncpy(name_buf, location_name, sizeof(name_buf) - 1);
  name_buf[sizeof(name_buf) - 1] = '\0';
  trimAsciiWhitespace(name_buf);
  if (name_buf[0] == '\0') {
    return;
  }

  const services::location::SavedLocation* locs = services::location::savedLocations();
  int target_slot = -1;
  for (uint8_t slot = 0; slot < services::location::kMaxSavedLocations; ++slot) {
    if (!locs[slot].valid) {
      continue;
    }
    if (namesEqualIgnoreCase(locs[slot].name, name_buf)) {
      target_slot = slot;
      break;
    }
  }

  if (target_slot < 0) {
    for (uint8_t slot = 0; slot < services::location::kMaxSavedLocations; ++slot) {
      if (!locs[slot].valid) {
        target_slot = slot;
        break;
      }
    }
  }

  if (target_slot < 0) {
    const uint8_t active = services::location::activeLocationIndex();
    if (active != services::location::kNoActiveSlot &&
        active < services::location::kMaxSavedLocations &&
        locs[active].valid) {
      target_slot = active;
    } else {
      target_slot = 0;
    }
    PR_SERIAL.printf("Location '%s': all slots full, overwriting slot %d ('%s')\n",
                  name_buf, target_slot, locs[target_slot].name);
  }

  if (!services::location::saveLocation(static_cast<uint8_t>(target_slot),
                                        name_buf,
                                        lat_str,
                                        lon_str,
                                        elev_ft_str)) {
    PR_SERIAL.printf("Location '%s' not saved: invalid coordinates/elevation\n", name_buf);
  }
}

const char* currentLocationName() {
  return services::location::activeLocationName();
}

bool containsIgnoreCase(const char* haystack, const char* needle) {
  if (needle == nullptr || needle[0] == '\0') {
    return true;
  }
  if (haystack == nullptr || haystack[0] == '\0') {
    return false;
  }

  const size_t hay_len = strlen(haystack);
  const size_t needle_len = strlen(needle);
  if (needle_len > hay_len) {
    return false;
  }

  for (size_t i = 0; i + needle_len <= hay_len; ++i) {
    size_t j = 0;
    for (; j < needle_len; ++j) {
      const unsigned char hc = static_cast<unsigned char>(haystack[i + j]);
      const unsigned char nc = static_cast<unsigned char>(needle[j]);
      if (std::tolower(hc) != std::tolower(nc)) {
        break;
      }
    }
    if (j == needle_len) {
      return true;
    }
  }
  return false;
}

int compareIgnoreCase(const char* a, const char* b) {
  if (a == nullptr) a = "";
  if (b == nullptr) b = "";
  while (*a != '\0' && *b != '\0') {
    const unsigned char ac = static_cast<unsigned char>(*a);
    const unsigned char bc = static_cast<unsigned char>(*b);
    const int lower_a = std::tolower(ac);
    const int lower_b = std::tolower(bc);
    if (lower_a != lower_b) {
      return (lower_a < lower_b) ? -1 : 1;
    }
    ++a;
    ++b;
  }
  if (*a == *b) {
    return 0;
  }
  return (*a == '\0') ? -1 : 1;
}

void formatLocalHistoryTime(uint32_t unix_time, char* out, size_t out_len) {
  if (out_len == 0) {
    return;
  }
  out[0] = '\0';
  time_t local_time = tzCalc_getLocalTimeFromCache(static_cast<time_t>(unix_time));
  struct tm* timeinfo = localtime(&local_time);
  if (timeinfo == nullptr) {
    return;
  }
  strftime(out, out_len, "%Y-%m-%d %H:%M:%S", timeinfo);
}

enum class HistorySortField : uint8_t {
  kLastSeen,
  kFirstSeen,
  kCallsign,
  kHex,
  kSquawk,
  kDep,
  kDest,
  kSpeed,
  kAltitude,
  kSightings,
  kTotalTurn,
  kMinRange,
  kTrackSamples,
};

constexpr uint32_t kMinHistoryDurationSec = 60;

HistorySortField parseHistorySortField(const String& sort) {
  if (sort.equalsIgnoreCase("firstSeen")) return HistorySortField::kFirstSeen;
  if (sort.equalsIgnoreCase("callsign")) return HistorySortField::kCallsign;
  if (sort.equalsIgnoreCase("hex")) return HistorySortField::kHex;
  if (sort.equalsIgnoreCase("squawk")) return HistorySortField::kSquawk;
  if (sort.equalsIgnoreCase("dep")) return HistorySortField::kDep;
  if (sort.equalsIgnoreCase("dest")) return HistorySortField::kDest;
  if (sort.equalsIgnoreCase("maxSpeed")) return HistorySortField::kSpeed;
  if (sort.equalsIgnoreCase("maxAlt")) return HistorySortField::kAltitude;
  if (sort.equalsIgnoreCase("sightings")) return HistorySortField::kSightings;
  if (sort.equalsIgnoreCase("totalTurn")) return HistorySortField::kTotalTurn;
  if (sort.equalsIgnoreCase("minRange")) return HistorySortField::kMinRange;
  if (sort.equalsIgnoreCase("trackSamples")) return HistorySortField::kTrackSamples;
  return HistorySortField::kLastSeen;
}

uint16_t historyHeadingNetDeltaDeg10(const services::flight_history::FlightHistoryRecord& record) {
  if (record.first_track_deg10 < 0 || record.last_track_deg10 < 0) {
    return 0;
  }
  int delta = static_cast<int>(record.last_track_deg10) - static_cast<int>(record.first_track_deg10);
  while (delta > 1800) {
    delta -= 3600;
  }
  while (delta < -1800) {
    delta += 3600;
  }
  return static_cast<uint16_t>(abs(delta));
}

const char* historyPathType(const services::flight_history::FlightHistoryRecord& record,
                            uint32_t duration_sec) {
  if (record.track_samples < 3 || duration_sec < 120) {
    return "unknown";
  }
  const uint16_t net_delta = historyHeadingNetDeltaDeg10(record);
  const uint16_t total_turn = record.total_turn_deg10;
  if (total_turn >= 900 || (total_turn >= 600 && net_delta <= 300)) {
    return "maneuvering";
  }
  if (total_turn <= 250 && net_delta <= 200) {
    return "transit";
  }
  return "mixed";
}

bool historyRecordMatches(const services::flight_history::FlightHistoryRecord& record,
                          const String& q,
                          const String& callsign,
                          const String& hex,
                          const String& squawk) {
  const uint32_t duration_sec = (record.last_seen_unix > record.first_seen_unix)
                                    ? (record.last_seen_unix - record.first_seen_unix)
                                    : 0;
  if (record.callsign[0] == '\0' || duration_sec < kMinHistoryDurationSec) {
    return false;
  }

  if (callsign.length() > 0 && !containsIgnoreCase(record.callsign, callsign.c_str())) {
    return false;
  }
  if (hex.length() > 0 && !containsIgnoreCase(record.hex, hex.c_str())) {
    return false;
  }
  if (squawk.length() > 0 && !containsIgnoreCase(record.squawk, squawk.c_str())) {
    return false;
  }
  if (q.length() > 0) {
    if (!containsIgnoreCase(record.callsign, q.c_str()) &&
        !containsIgnoreCase(record.hex, q.c_str()) &&
        !containsIgnoreCase(record.squawk, q.c_str())) {
      return false;
    }
  }
  return true;
}

bool historyLess(const services::flight_history::FlightHistoryRecord& lhs,
                 const services::flight_history::FlightHistoryRecord& rhs,
                 HistorySortField field) {
  int compare = 0;
  switch (field) {
    case HistorySortField::kFirstSeen:
      if (lhs.first_seen_unix != rhs.first_seen_unix) return lhs.first_seen_unix < rhs.first_seen_unix;
      break;
    case HistorySortField::kCallsign:
      compare = compareIgnoreCase(lhs.callsign, rhs.callsign);
      if (compare != 0) return compare < 0;
      break;
    case HistorySortField::kHex:
      compare = compareIgnoreCase(lhs.hex, rhs.hex);
      if (compare != 0) return compare < 0;
      break;
    case HistorySortField::kSquawk:
      compare = compareIgnoreCase(lhs.squawk, rhs.squawk);
      if (compare != 0) return compare < 0;
      break;
    case HistorySortField::kDep:
      compare = compareIgnoreCase(lhs.dep_icao, rhs.dep_icao);
      if (compare != 0) return compare < 0;
      break;
    case HistorySortField::kDest:
      compare = compareIgnoreCase(lhs.dest_icao, rhs.dest_icao);
      if (compare != 0) return compare < 0;
      break;
    case HistorySortField::kSpeed:
      if (lhs.max_speed_x10 != rhs.max_speed_x10) return lhs.max_speed_x10 < rhs.max_speed_x10;
      break;
    case HistorySortField::kAltitude:
      if (lhs.max_alt_ft != rhs.max_alt_ft) return lhs.max_alt_ft < rhs.max_alt_ft;
      break;
    case HistorySortField::kSightings:
      if (lhs.sightings != rhs.sightings) return lhs.sightings < rhs.sightings;
      break;
    case HistorySortField::kTotalTurn:
      if (lhs.total_turn_deg10 != rhs.total_turn_deg10) return lhs.total_turn_deg10 < rhs.total_turn_deg10;
      break;
    case HistorySortField::kMinRange:
      if (lhs.min_range_dm != rhs.min_range_dm) return lhs.min_range_dm < rhs.min_range_dm;
      break;
    case HistorySortField::kTrackSamples:
      if (lhs.track_samples != rhs.track_samples) return lhs.track_samples < rhs.track_samples;
      break;
    case HistorySortField::kLastSeen:
    default:
      if (lhs.last_seen_unix != rhs.last_seen_unix) return lhs.last_seen_unix < rhs.last_seen_unix;
      break;
  }

  if (lhs.last_seen_unix != rhs.last_seen_unix) return lhs.last_seen_unix < rhs.last_seen_unix;
  if (lhs.first_seen_unix != rhs.first_seen_unix) return lhs.first_seen_unix < rhs.first_seen_unix;
  compare = compareIgnoreCase(lhs.callsign, rhs.callsign);
  if (compare != 0) return compare < 0;
  compare = compareIgnoreCase(lhs.hex, rhs.hex);
  if (compare != 0) return compare < 0;
  return compareIgnoreCase(lhs.squawk, rhs.squawk) < 0;
}

uint32_t parseUIntArg(const String& value, uint32_t fallback) {
  if (value.length() == 0) {
    return fallback;
  }
  return static_cast<uint32_t>(strtoul(value.c_str(), nullptr, 10));
}

bool isDescSort(const String& value) {
  return value.equalsIgnoreCase("desc") || value == "1" || value.equalsIgnoreCase("true");
}

void handleGetHistory() {
#if PLANE_RADAR_ENABLE_FLIGHT_HISTORY
  std::vector<services::flight_history::FlightHistoryRecord> records;
  services::flight_history::HistoryStorageStats stats;
  services::flight_history::loadRecords(records, &stats);

  const String q = s_server.arg("q");
  const String callsign = s_server.arg("callsign");
  const String hex = s_server.arg("hex");
  const String squawk = s_server.arg("squawk");
  const String sort = s_server.arg("sort");
  const bool desc = isDescSort(s_server.arg("dir"));
  const uint32_t limit = std::min<uint32_t>(std::max<uint32_t>(parseUIntArg(s_server.arg("limit"), 50), 1), 200);
  const uint32_t offset = parseUIntArg(s_server.arg("offset"), 0);

  std::vector<const services::flight_history::FlightHistoryRecord*> filtered;
  filtered.reserve(records.size());
  for (const auto& record : records) {
    if (historyRecordMatches(record, q, callsign, hex, squawk)) {
      filtered.push_back(&record);
    }
  }

  const HistorySortField sort_field = parseHistorySortField(sort);
  std::sort(filtered.begin(), filtered.end(), [=](const services::flight_history::FlightHistoryRecord* lhs,
                                                 const services::flight_history::FlightHistoryRecord* rhs) {
    return desc ? historyLess(*rhs, *lhs, sort_field) : historyLess(*lhs, *rhs, sort_field);
  });

  const size_t total = filtered.size();
  const size_t start = std::min<size_t>(offset, total);
  const size_t end = std::min<size_t>(start + limit, total);

  JsonDocument doc;
  doc["enabled"] = true;
  doc["total"] = static_cast<uint32_t>(records.size());
  doc["filtered"] = static_cast<uint32_t>(total);
  doc["offset"] = static_cast<uint32_t>(start);
  doc["limit"] = static_cast<uint32_t>(limit);
  doc["usedBytes"] = stats.used_bytes;
  doc["totalBytes"] = stats.total_bytes;
  doc["fileCount"] = stats.file_count;

  JsonArray arr = doc["records"].to<JsonArray>();
  for (size_t i = start; i < end; ++i) {
    const auto& record = *filtered[i];
    JsonObject o = arr.add<JsonObject>();
    char first_seen[20];
    char last_seen[20];
    formatLocalHistoryTime(record.first_seen_unix, first_seen, sizeof(first_seen));
    formatLocalHistoryTime(record.last_seen_unix, last_seen, sizeof(last_seen));
    o["firstSeen"] = record.first_seen_unix;
    o["lastSeen"] = record.last_seen_unix;
    o["firstSeenText"] = first_seen;
    o["lastSeenText"] = last_seen;
    o["hex"] = record.hex;
    o["callsign"] = record.callsign;
    o["squawk"] = record.squawk;
    o["dep"] = record.dep_icao;
    o["dest"] = record.dest_icao;
    o["location"] = record.location_name;
    o["maxSpeedKts"] = static_cast<uint16_t>((record.max_speed_x10 + 5) / 10);
    o["maxAltFt"] = record.max_alt_ft;
    o["sightings"] = record.sightings;
    const uint32_t duration_sec = (record.last_seen_unix > record.first_seen_unix)
                      ? (record.last_seen_unix - record.first_seen_unix)
                      : 0;
    o["durationSec"] = duration_sec;
    o["trackSamples"] = record.track_samples;
    o["firstTrackDeg"] = (record.first_track_deg10 >= 0)
                  ? (record.first_track_deg10 / 10.0f)
                  : -1.0f;
    o["lastTrackDeg"] = (record.last_track_deg10 >= 0)
                 ? (record.last_track_deg10 / 10.0f)
                 : -1.0f;
    o["headingNetDeltaDeg"] = historyHeadingNetDeltaDeg10(record) / 10.0f;
    o["headingTotalTurnDeg"] = record.total_turn_deg10 / 10.0f;
    o["firstBearingDeg"] = (record.first_bearing_deg10 != 65535)
                  ? (record.first_bearing_deg10 / 10.0f)
                  : -1.0f;
    o["lastBearingDeg"] = (record.last_bearing_deg10 != 65535)
                   ? (record.last_bearing_deg10 / 10.0f)
                   : -1.0f;
    o["minRangeKm"] = (record.min_range_dm != 65535)
                 ? (record.min_range_dm / 10.0f)
                 : -1.0f;
    o["maxAbsVertRateFpm"] = record.max_abs_vert_rate_fpm;
    o["pathType"] = historyPathType(record, duration_sec);
  }

  String out;
  serializeJson(doc, out);
  s_server.send(200, "application/json", out);
#else
  s_server.send(200, "application/json",
                "{\"enabled\":false,\"total\":0,\"filtered\":0,\"records\":[]}");
#endif
}

void handleClearHistory() {
#if PLANE_RADAR_ENABLE_FLIGHT_HISTORY
  const bool ok = services::flight_history::clearAll();
  s_server.send(ok ? 200 : 500, "application/json",
                ok ? "{\"ok\":true}" : "{\"ok\":false,\"error\":\"clear failed\"}");
#else
  s_server.send(200, "application/json", "{\"ok\":true}");
#endif
}

void handleGetRadar() {
  JsonDocument doc;
  doc["lat"] = services::location::lat();
  doc["lon"] = services::location::lon();
  doc["locationName"] = currentLocationName();
  doc["elevFt"] = services::location::elevationFt();
  doc["rangeIndex"] = ui::radar::rangeIndex();
  doc["useMiles"] = ui::radar::useMiles();
  doc["showRunways"] = ui::radar::showRunways();
  doc["airportCategoryMask"] = ui::radar::airportCategoryMask();
  const auto nearby = services::nearby_airports::status();
  doc["nearbyAirportsStatus"] =
      nearby.status == services::nearby_airports::Status::kReady ? "ready" :
      nearby.status == services::nearby_airports::Status::kError ? "error" :
      nearby.status == services::nearby_airports::Status::kPending ? "pending" : "disabled";
  doc["nearbyAirportsError"] = nearby.error;
  doc["nearbyAirportsCount"] = nearby.airports;
  doc["nearbyRunwaysCount"] = nearby.runways;
  doc["showGround"] = ui::radar::showGroundAircraft();
  doc["clockWindowSec"] = ui::radar::clockMinuteWindowSec();
  doc["clockOnly"] = ui::radar::clockOnlyModeEnabled();
  doc["radarOnly"] = ui::radar::radarOnlyModeEnabled();
  doc["startupModeEnabled"] = ui::radar::startupModeEnabled();
  const auto display_mode = ui::radar::displayMode();
  doc["displayMode"] =
      display_mode == ui::radar::DisplayMode::kClock ? "clock" :
      display_mode == ui::radar::DisplayMode::kRadar ? "radar" :
      display_mode == ui::radar::DisplayMode::kMetar ? "metar" :
      display_mode == ui::radar::DisplayMode::kRadarMetar ? "radarMetar" : "auto";
  doc["clockSweep"] = ui::radar::clockSecondHandSweepEnabled();
  doc["clockDigital"] = ui::radar::clockStyle() == ui::radar::ClockStyle::kDigital;
  doc["clockFlip"] = ui::radar::clockStyle() == ui::radar::ClockStyle::kFlip;
  char flip_color[8];
  snprintf(flip_color, sizeof(flip_color), "#%06lx",
           static_cast<unsigned long>(ui::radar::flipClockColor()));
  doc["flipClockColor"] = flip_color;
  doc["clock24Hour"] = ui::radar::clockUse24HourFormat();
  doc["tempUnit"] = services::weather::temperatureUnitCode();
  doc["tempLabel"] = services::weather::temperatureLabel();
  doc["tempAvailable"] = services::weather::hasTemperature();
  doc["radarSweep"] = ui::radar::radarSweepEnabled();
  doc["buzzerEnabled"] = ui::radar::buzzerEnabled();
  doc["flightHistoryEnabled"] = ui::radar::flightHistoryEnabled();
  doc["nightModeEnabled"] = ui::radar::nightModeEnabled();
  doc["nightModeStart"] = ui::radar::nightModeStart();
  doc["nightModeEnd"] = ui::radar::nightModeEnd();
  doc["alarmEnabled"] = ui::radar::alarmEnabled();
  doc["alarmTime"] = ui::radar::alarmTime();

  String out;
  serializeJson(doc, out);
  s_server.send(200, "application/json", out);
}

void handleGetLocations() {
  JsonDocument doc;
  doc["max"] = static_cast<int>(services::location::kMaxSavedLocations);
  const uint8_t active = services::location::activeLocationIndex();
  doc["active"] =
      active == services::location::kNoActiveSlot ? -1 : static_cast<int>(active);

  JsonArray arr = doc["locations"].to<JsonArray>();
  const services::location::SavedLocation* locs = services::location::savedLocations();
  for (uint8_t slot = 0; slot < services::location::kMaxSavedLocations; ++slot) {
    JsonObject o = arr.add<JsonObject>();
    o["slot"] = slot;
    o["valid"] = locs[slot].valid;
    o["name"] = locs[slot].name;
    o["lat"] = locs[slot].lat;
    o["lon"] = locs[slot].lon;
    o["elevFt"] = locs[slot].elev_ft;
    o["active"] = (active == slot);
    const auto runway_status = services::runway_cache::status(slot);
    o["runwayStatus"] = runway_status == services::runway_cache::Status::kReady ? "ready" :
               runway_status == services::runway_cache::Status::kNoData ? "no_data" :
               runway_status == services::runway_cache::Status::kPending ? "pending" :
               runway_status == services::runway_cache::Status::kError ? "error" : "not_fetched";
    if (runway_status == services::runway_cache::Status::kError ||
        runway_status == services::runway_cache::Status::kNoData) {
      const char* detail = services::runway_cache::lastErrorDetail(slot);
      if (detail[0] != '\0') {
        o["runwayError"] = detail;
      }
    }
  }

  String out;
  serializeJson(doc, out);
  s_server.send(200, "application/json", out);
}

const char* runwayStatusName(services::runway_cache::Status status) {
  switch (status) {
    case services::runway_cache::Status::kReady: return "Ready";
    case services::runway_cache::Status::kNoData: return "No runway data found";
    case services::runway_cache::Status::kPending: return "Pending";
    case services::runway_cache::Status::kError: return "Retry pending";
    default: return "Not fetched";
  }
}

void handleGetBriefing() {
  JsonDocument doc;
  const uint8_t active_slot = services::location::activeLocationIndex();
  const auto* locations = services::location::savedLocations();
  const bool has_airport = active_slot < services::location::kMaxSavedLocations &&
                           locations[active_slot].valid;
  const char* airport = has_airport ? locations[active_slot].name : "";
  doc["airport"] = airport;
  doc["elevationFt"] = services::location::elevationFt();
  doc["temperature"] = services::weather::hasTemperature()
                           ? services::weather::temperatureLabel() : "Unavailable";
  doc["weatherAgeSec"] = services::weather::weatherAgeSeconds();
  const char* metar_raw = services::weather::briefingMetarRaw();
  const char* metar_decoded = services::weather::briefingMetarDecoded();
  const uint32_t metar_obs_unix = services::weather::briefingMetarObsUnix();
  const bool metar_matches = strcmp(services::weather::briefingMetarAirport(), airport) == 0;
  doc["metar"] = metar_matches && metar_raw[0] ? metar_raw : "Unavailable";
  doc["metarDecoded"] = metar_matches && metar_decoded[0] ? metar_decoded : "Unavailable";
  const time_t now = time(nullptr);
  doc["metarAgeSec"] = metar_matches && metar_obs_unix > 0 &&
                          now >= static_cast<time_t>(metar_obs_unix)
      ? static_cast<uint32_t>(now - static_cast<time_t>(metar_obs_unix)) : 0;
  doc["runwayStatus"] = has_airport
      ? runwayStatusName(services::runway_cache::status(active_slot)) : "Custom location";
  doc["currentAircraft"] = static_cast<uint32_t>(services::adsb::aircraftCount());

  uint32_t hourly[24] = {};
  uint32_t arrivals = 0;
  uint32_t departures = 0;
  JsonArray routes = doc["routes"].to<JsonArray>();
#if PLANE_RADAR_ENABLE_FLIGHT_HISTORY
  std::vector<services::flight_history::FlightHistoryRecord> records;
  services::flight_history::loadRecords(records);
  const bool is_icao = strlen(airport) == 4;
  for (const auto& record : records) {
    const bool arrival = is_icao && strcmp(record.dest_icao, airport) == 0;
    const bool departure = is_icao && strcmp(record.dep_icao, airport) == 0;
    if (!arrival && !departure) continue;
    if (arrival) ++arrivals;
    if (departure) ++departures;
    const time_t local = tzCalc_getLocalTimeFromCache(static_cast<time_t>(record.last_seen_unix));
    const tm* local_tm = localtime(&local);
    if (local_tm != nullptr && local_tm->tm_hour >= 0 && local_tm->tm_hour < 24) {
      ++hourly[local_tm->tm_hour];
    }
    if (routes.size() < 8) {
      JsonObject route = routes.add<JsonObject>();
      route["callsign"] = record.callsign;
      route["direction"] = arrival ? "Arrival from" : "Departure to";
      route["other"] = arrival ? record.dep_icao : record.dest_icao;
      char last_seen[20];
      formatLocalHistoryTime(record.last_seen_unix, last_seen, sizeof(last_seen));
      route["lastSeen"] = last_seen;
    }
  }
#endif
  doc["arrivals"] = 0;
  doc["departures"] = 0;
  JsonArray heatmap = doc["hourly"].to<JsonArray>();
  for (const uint32_t count : hourly) heatmap.add(count);
  String out;
  serializeJson(doc, out);
  s_server.send(200, "application/json", out);
}

void handlePostBriefingRefresh() {
  services::weather::pollNow();
  const uint8_t active_slot = services::location::activeLocationIndex();
  const auto* locations = services::location::savedLocations();
  const bool ok = active_slot < services::location::kMaxSavedLocations && locations[active_slot].valid &&
                  services::weather::fetchBriefingMetarNow(locations[active_slot].name);
  s_server.send(ok ? 200 : 502, "application/json", ok ? "{\"ok\":true}" :
                "{\"ok\":false,\"error\":\"METAR unavailable\"}");
}

void handlePostLocations() {
  JsonDocument doc;
  if (deserializeJson(doc, s_server.arg("plain"))) {
    s_server.send(400, "application/json", "{\"ok\":false,\"error\":\"bad json\"}");
    return;
  }

  const char* action = doc["action"] | "";
  const uint8_t slot = doc["slot"].as<uint8_t>();

  if (strcmp(action, "use") == 0) {
    if (!services::location::setActiveLocation(slot)) {
      s_server.send(400, "application/json", "{\"ok\":false,\"error\":\"invalid slot\"}");
      return;
    }
    services::runway_cache::requestSlot(slot, true);
    ui::radarDisplayShowLocationNameOverlay(
        services::location::savedLocations()[slot].name);
    ui::radarDisplayDraw();
  } else if (strcmp(action, "refresh_runways") == 0) {
    if (slot >= services::location::kMaxSavedLocations ||
        !services::location::savedLocations()[slot].valid) {
      s_server.send(400, "application/json", "{\"ok\":false,\"error\":\"invalid slot\"}");
      return;
    }
    services::runway_cache::requestSlot(slot, true, true);
  } else if (strcmp(action, "delete") == 0) {
    services::location::deleteLocation(slot);
    services::runway_cache::invalidateSlot(slot);
  } else if (strcmp(action, "save") == 0) {
    char identifier[5];
    double lat = 0.0;
    double lon = 0.0;
    int32_t elev_ft = 0;
    if (!normalizeAirportIdentifier(doc["airport"] | "", identifier, sizeof(identifier)) ||
        !lookupAirportLocation(identifier, &lat, &lon, &elev_ft)) {
      s_server.send(400, "application/json",
                    "{\"ok\":false,\"error\":\"airport not found\"}");
      return;
    }

    char lat_buf[24];
    char lon_buf[24];
    char elev_buf[16];
    snprintf(lat_buf, sizeof(lat_buf), "%.6f", lat);
    snprintf(lon_buf, sizeof(lon_buf), "%.6f", lon);
    snprintf(elev_buf, sizeof(elev_buf), "%ld", static_cast<long>(elev_ft));

    if (!services::location::saveLocation(slot, identifier, lat_buf, lon_buf,
                                          elev_buf)) {
      s_server.send(400, "application/json",
                    "{\"ok\":false,\"error\":\"invalid location\"}");
      return;
    }
    services::runway_cache::invalidateSlot(slot);
    services::runway_cache::requestSlot(slot, true);
  } else {
    s_server.send(400, "application/json", "{\"ok\":false,\"error\":\"bad action\"}");
    return;
  }

  s_server.send(200, "application/json", "{\"ok\":true}");
}

void handlePostRadar() {
  JsonDocument doc;
  if (deserializeJson(doc, s_server.arg("plain"))) {
    s_server.send(400, "application/json", "{\"ok\":false,\"error\":\"bad json\"}");
    return;
  }

  if (!doc["flipClockColor"].isUnbound()) {
    uint32_t color;
    const JsonString text = doc["flipClockColor"].as<JsonString>();
    if (!ui::radar::parseFlipClockColor(text.c_str(), text.size(), &color)) {
      s_server.send(400, "application/json",
                    "{\"ok\":false,\"error\":\"invalid flip clock color\"}");
      return;
    }
    if (!ui::radar::saveFlipClockColor(color)) {
      s_server.send(500, "application/json",
                    "{\"ok\":false,\"error\":\"failed to save flip clock color\"}");
      return;
    }
  }

  const double previous_lat = services::location::lat();
  const double previous_lon = services::location::lon();
  const int32_t previous_elev_ft = services::location::elevationFt();
  const bool location_override_active =
      services::location::displayOverrideActive();

  char lat_buf[24];
  char lon_buf[24];
  char elev_buf[16];
  snprintf(lat_buf, sizeof(lat_buf), "%.6f", doc["lat"].as<double>());
  snprintf(lon_buf, sizeof(lon_buf), "%.6f", doc["lon"].as<double>());
  snprintf(elev_buf, sizeof(elev_buf), "%ld", static_cast<long>(doc["elevFt"].as<long>()));
  const bool location_saved =
      services::location::saveFromStrings(lat_buf, lon_buf, elev_buf);
  if (!location_saved) {
    PR_SERIAL.println("Invalid lat/lon/elev in API - keeping previous location");
  }
  const bool location_changed =
      location_saved &&
      (services::location::lat() != previous_lat ||
       services::location::lon() != previous_lon ||
       services::location::elevationFt() != previous_elev_ft);
  upsertLocationByName(doc["locationName"] | "", lat_buf, lon_buf, elev_buf);

  ui::radar::saveMilesFromPortal(checkboxArg(doc, "useMiles"));
  ui::radar::saveRunwaysFromPortal(checkboxArg(doc, "showRunways"));
  if (!doc["airportCategoryMask"].isNull()) {
    ui::radar::saveAirportCategoryMask(doc["airportCategoryMask"].as<uint8_t>());
  }
  ui::radar::saveShowGroundAircraftFromPortal(checkboxArg(doc, "showGround"));

  char range_buf[8];
  snprintf(range_buf, sizeof(range_buf), "%ld",
           static_cast<long>(doc["rangeIndex"].as<long>()));
  ui::radar::saveRangeIndexFromPortal(range_buf);

  char clock_buf[8];
  snprintf(clock_buf, sizeof(clock_buf), "%ld", static_cast<long>(doc["clockWindowSec"].as<long>()));
  ui::radar::saveClockMinuteWindowSecFromPortal(clock_buf);
  ui::radar::saveClockSecondHandSweepFromPortal(checkboxArg(doc, "clockSweep"));
  const auto previous_clock_style = ui::radar::clockStyle();
  if (!doc["clockFlip"].isNull() && doc["clockFlip"].as<bool>()) {
    ui::radar::setClockStyle(ui::radar::ClockStyle::kFlip);
  } else if (!doc["clockFlip"].isNull() ||
             previous_clock_style != ui::radar::ClockStyle::kFlip) {
    ui::radar::saveClockDigitalModeFromPortal(checkboxArg(doc, "clockDigital"));
  }
  ui::radar::saveClockUse24HourFromPortal(checkboxArg(doc, "clock24Hour"));
  services::weather::saveTemperatureUnitFromPortal(stringArg(doc, "tempUnit"));
  ui::radar::saveRadarSweepFromPortal(checkboxArg(doc, "radarSweep"));
  ui::radar::saveBuzzerEnabledFromPortal(checkboxArg(doc, "buzzerEnabled"));
  ui::radar::saveFlightHistoryFromPortal(checkboxArg(doc, "flightHistoryEnabled"));
  ui::radar::saveStartupModeFromPortal(
      checkboxArg(doc, "startupModeEnabled"));
  ui::radar::saveNightModeFromPortal(checkboxArg(doc, "nightModeEnabled"),
                                      stringArg(doc, "nightModeStart"),
                                      stringArg(doc, "nightModeEnd"));
  ui::radar::saveAlarmFromPortal(checkboxArg(doc, "alarmEnabled"),
                                  stringArg(doc, "alarmTime"));

  // Resolve and save display mode once so "clockOnly=true, radarOnly=false"
  // does not get overwritten back to auto by a second setter call.
  const char* requested_mode = doc["displayMode"] | "";
  ui::radar::DisplayMode mode = ui::radar::DisplayMode::kAuto;
  if (strcmp(requested_mode, "radar") == 0) {
    mode = ui::radar::DisplayMode::kRadar;
  } else if (strcmp(requested_mode, "clock") == 0) {
    mode = ui::radar::DisplayMode::kClock;
  } else if (strcmp(requested_mode, "metar") == 0) {
    mode = ui::radar::DisplayMode::kMetar;
  } else if (strcmp(requested_mode, "radarMetar") == 0) {
    mode = ui::radar::DisplayMode::kRadarMetar;
  } else if (doc["radarOnly"].as<bool>()) {
    mode = ui::radar::DisplayMode::kRadar;
  } else if (doc["clockOnly"].as<bool>()) {
    mode = ui::radar::DisplayMode::kClock;
  }
  const ui::radar::DisplayMode previous_mode = ui::radar::displayMode();
  ui::radar::setDisplayMode(mode);

  // Keep unrelated saves from interrupting the current screen, but clear a
  // temporary swipe override when it would hide the saved display mode.
  const bool mode_changed = mode != previous_mode;
  const bool swipe_override_active = ui::radar::hasSwipeDisplayOverride();
  if (mode_changed || swipe_override_active ||
      previous_clock_style != ui::radar::clockStyle() || location_changed ||
      (location_saved && location_override_active)) {
    ui::radar::clearSwipeDisplayOverride();
    ui::radarDisplayDraw();
  }
  s_server.send(200, "application/json", "{\"ok\":true}");
}

void handleGetMetarConfig() {
  JsonDocument doc;
  doc["base"] = services::metar::baseAirport();
  doc["metarDwellSec"] = services::metar::metarDwellSeconds();
  doc["radarDwellSec"] = services::metar::radarDwellSeconds();
  const auto mode = ui::radar::displayMode();
  doc["mode"] = mode == ui::radar::DisplayMode::kRadarMetar ? "radarMetar" : "metar";
  JsonArray selected = doc["selected"].to<JsonArray>();
  for (size_t i = 0; i < services::metar::selectedAirportCount(); ++i) {
    char ident[5];
    if (services::metar::selectedAirport(i, ident, sizeof(ident))) {
      selected.add(ident);
    }
  }
  String out;
  serializeJson(doc, out);
  s_server.send(200, "application/json", out);
}

void handleGetMetarHistory() {
  const size_t count = services::metar::historyCount();
  s_server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  s_server.send(200, "application/json", "");
  s_server.sendContent("{\"reports\":[");
  bool first = true;
  for (size_t i = 0; i < count; ++i) {
    services::metar::HistoryEntry entry;
    if (!services::metar::copyHistoryEntry(i, &entry)) {
      continue;
    }
    JsonDocument doc;
    doc["ident"] = entry.ident;
    doc["raw"] = entry.raw;
    doc["receivedAt"] = entry.received_at_unix;
    doc["receivedAgeSec"] = entry.received_age_seconds;
    String serialized;
    serializeJson(doc, serialized);
    if (!first) {
      s_server.sendContent(",");
    }
    s_server.sendContent(serialized);
    first = false;
  }
  s_server.sendContent("]}");
}

void handleGetMetarAirport() {
  char ident[5];
  if (!normalizeAirportIdentifier(s_server.arg("ident").c_str(), ident,
                                  sizeof(ident)) ||
      strlen(ident) != 4) {
    s_server.send(400, "application/json",
                  "{\"ok\":false,\"error\":\"invalid airport identifier\"}");
    return;
  }

  services::metar::NearbyAirport airport;
  if (!services::metar::airportByIdent(ident, &airport)) {
    s_server.send(502, "application/json",
                  "{\"ok\":false,\"error\":\"lookup failed or station does not report METAR\"}");
    return;
  }

  JsonDocument doc;
  JsonObject result = doc["airport"].to<JsonObject>();
  result["ident"] = airport.ident;
  result["name"] = airport.name;
  String out;
  serializeJson(doc, out);
  s_server.send(200, "application/json", out);
}

void handleGetNearbyMetars() {
  char base[5];
  if (!normalizeAirportIdentifier(s_server.arg("airport").c_str(), base,
                                  sizeof(base)) ||
      strlen(base) != 4) {
    s_server.send(400, "application/json",
                  "{\"ok\":false,\"error\":\"invalid airport identifier\"}");
    return;
  }

  services::metar::NearbyAirport airports[services::metar::kNearbyAirportCount];
  size_t count = 0;
  if (!services::metar::nearbyAirports(base, airports,
                                       services::metar::kNearbyAirportCount,
                                       &count)) {
    s_server.send(502, "application/json",
                  "{\"ok\":false,\"error\":\"airport lookup failed\"}");
    return;
  }

  JsonDocument doc;
  doc["base"] = base;
  JsonArray results = doc["airports"].to<JsonArray>();
  for (size_t i = 0; i < count; ++i) {
    JsonObject airport = results.add<JsonObject>();
    airport["ident"] = airports[i].ident;
    airport["name"] = airports[i].name;
    airport["distanceKm"] = airports[i].distance_km;
    airport["selected"] = false;
    for (size_t j = 0; j < services::metar::selectedAirportCount(); ++j) {
      char selected[5];
      if (services::metar::selectedAirport(j, selected, sizeof(selected)) &&
          strcmp(selected, airports[i].ident) == 0) {
        airport["selected"] = true;
        break;
      }
    }
  }
  String out;
  serializeJson(doc, out);
  s_server.send(200, "application/json", out);
}

void handlePostMetarConfig() {
  JsonDocument doc;
  if (deserializeJson(doc, s_server.arg("plain"))) {
    s_server.send(400, "application/json",
                  "{\"ok\":false,\"error\":\"bad json\"}");
    return;
  }
  const char* base = doc["base"] | "";
  const char* requested_mode = doc["mode"] | "metar";
  const JsonArrayConst airport_values = doc["airports"].as<JsonArrayConst>();
  if (airport_values.isNull() ||
      airport_values.size() > services::metar::kMaxSelectedAirports) {
    s_server.send(400, "application/json",
                  "{\"ok\":false,\"error\":\"invalid airport selection\"}");
    return;
  }
  const bool radar_metar = strcmp(requested_mode, "radarMetar") == 0;
  if (!radar_metar && strcmp(requested_mode, "metar") != 0) {
    s_server.send(400, "application/json",
                  "{\"ok\":false,\"error\":\"invalid display mode\"}");
    return;
  }
  const uint32_t metar_dwell = doc["metarDwellSec"] | 0U;
  const uint32_t radar_dwell = doc["radarDwellSec"] | 0U;
  if (metar_dwell > UINT8_MAX || radar_dwell > UINT16_MAX) {
    s_server.send(400, "application/json",
                  "{\"ok\":false,\"error\":\"invalid display timing\"}");
    return;
  }

  const char* selected[services::metar::kMaxSelectedAirports];
  size_t count = 0;
  for (JsonVariantConst value : airport_values) {
    if (!value.is<const char*>() || count >= services::metar::kMaxSelectedAirports) {
      s_server.send(400, "application/json",
                    "{\"ok\":false,\"error\":\"invalid airport selection\"}");
      return;
    }
    selected[count++] = value.as<const char*>();
  }
  if (!services::metar::saveConfiguration(
          base, selected, count, static_cast<uint8_t>(metar_dwell),
          static_cast<uint16_t>(radar_dwell))) {
    s_server.send(400, "application/json",
                  "{\"ok\":false,\"error\":\"invalid or unsaved configuration\"}");
    return;
  }
  ui::radar::setDisplayMode(radar_metar ? ui::radar::DisplayMode::kRadarMetar
                                         : ui::radar::DisplayMode::kMetar);
  ui::radarDisplayDraw();
  s_server.send(200, "application/json", "{\"ok\":true}");
}

void handlePostMetarRefresh() {
  if (!services::metar::refreshNow()) {
    s_server.send(409, "application/json",
                  "{\"ok\":false,\"error\":\"refresh unavailable or already pending\"}");
    return;
  }
  s_server.send(202, "application/json", "{\"ok\":true}");
}

void handleGetMetarRefreshStatus() {
  services::metar::RefreshStatus status;
  services::metar::getRefreshStatus(&status);
  JsonDocument doc;
  doc["pending"] = status.pending;
  doc["queued"] = status.queued;
  doc["finished"] = status.finished;
  doc["succeeded"] = status.succeeded;
  doc["completed"] = status.completed_reports;
  doc["total"] = status.total_reports;
  String out;
  serializeJson(doc, out);
  s_server.send(200, "application/json", out);
}

void handleGetAdsbSettings() {
  JsonDocument doc;
  char masked[32];
  const bool has_key = services::adsb::getAirlabsApiKeyMasked(masked, sizeof(masked));
  doc["ok"] = true;
  doc["hasAirlabsKey"] = has_key;
  doc["airlabsKeyMasked"] = has_key ? masked : "";

  String out;
  serializeJson(doc, out);
  s_server.send(200, "application/json", out);
}

void handlePostAdsbSettings() {
  JsonDocument doc;
  if (deserializeJson(doc, s_server.arg("plain"))) {
    s_server.send(400, "application/json", "{\"ok\":false,\"error\":\"bad json\"}");
    return;
  }

  if (doc["clearAirlabsKey"].as<bool>()) {
    services::adsb::clearAirlabsApiKeyFromPortal();
  } else if (doc["airlabsApiKey"].is<const char*>()) {
    if (!services::adsb::saveAirlabsApiKeyFromPortal(doc["airlabsApiKey"].as<const char*>())) {
      s_server.send(400, "application/json",
                    "{\"ok\":false,\"error\":\"invalid api key\"}");
      return;
    }
  }

  handleGetAdsbSettings();
}

void handleGetDevice() {
  JsonDocument doc;
  doc["version"] = PLANE_RADAR_VERSION;
  doc["repo_version_date"] = PLANE_RADAR_REPO_DATE;
  doc["hostname"] = config::kPortalHostname;
  doc["mdns"] = String(config::kPortalHostname) + ".local";
  doc["ip"] = WiFi.localIP().toString();
  doc["ssid"] = WiFi.SSID();
  
  // Add chip info
  esp_chip_info_t chip_info;
  esp_chip_info(&chip_info);
  const char* chip_model = "Unknown";
  if (chip_info.model == CHIP_ESP32S3) {
    chip_model = "ESP32-S3";
  } else if (chip_info.model == CHIP_ESP32) {
    chip_model = "ESP32";
  }
  doc["chip"] = chip_model;
  doc["cores"] = chip_info.cores;
  doc["revision"] = chip_info.revision;
  
  // Get MAC address
  uint8_t mac[6];
  esp_read_mac(mac, ESP_MAC_WIFI_STA);
  char mac_str[18];
  snprintf(mac_str, sizeof(mac_str), "%02X:%02X:%02X:%02X:%02X:%02X",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
  doc["mac"] = mac_str;
  
  // Add reboot diagnostics
  Preferences prefs;
  if (prefs.begin("plane_radar", true)) {
    uint32_t reboot_count = prefs.getUInt("reboot_count", 0);
    String last_reset_reason = prefs.getString("last_reset_rsn", "unknown");
    uint32_t last_reset_time = prefs.getULong("last_reset_time", 0);
    prefs.end();
    
    doc["reboot_count"] = reboot_count;
    doc["last_reset_reason"] = last_reset_reason;
    doc["last_reset_time"] = last_reset_time;
  }
  services::reboot_log::writeLogJson(doc["reboot_log"].to<JsonArray>());
  
  String out;
  serializeJson(doc, out);
  s_server.send(200, "application/json", out);
}

void handleGetRebootLog() {
  JsonDocument doc;
  services::reboot_log::writeLogJson(doc["reboot_log"].to<JsonArray>());

  String out;
  serializeJson(doc, out);
  s_server.send(200, "application/json", out);
}

bool getCoreDumpImage(size_t* address, size_t* size, esp_err_t* out_error) {
  esp_err_t error = esp_core_dump_image_check();
  if (error == ESP_OK) {
    error = esp_core_dump_image_get(address, size);
  }
  if (out_error != nullptr) {
    *out_error = error;
  }
  return error == ESP_OK;
}

void handleGetCoreDumpStatus() {
  size_t address = 0;
  size_t size = 0;
  esp_err_t error = ESP_OK;
  const bool available = getCoreDumpImage(&address, &size, &error);

  JsonDocument doc;
  doc["available"] = available;
  const esp_partition_t* partition = esp_partition_find_first(
      ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_COREDUMP, nullptr);
  doc["partition_size_bytes"] = partition != nullptr ? partition->size : 0;
  if (available) {
    doc["size_bytes"] = size;
    esp_core_dump_summary_t summary = {};
    const esp_err_t summary_error = esp_core_dump_get_summary(&summary);
    if (summary_error == ESP_OK) {
      services::reboot_log::writeCoreDumpSummary(
          doc["summary"].to<JsonObject>(), summary);
    } else {
      doc["summary_error"] = esp_err_to_name(summary_error);
    }
  } else {
    doc["error"] = esp_err_to_name(error);
  }

  String out;
  serializeJson(doc, out);
  s_server.send(200, "application/json", out);
}

void handleGetCoreDump() {
  size_t address = 0;
  size_t size = 0;
  esp_err_t error = ESP_OK;
  if (!getCoreDumpImage(&address, &size, &error)) {
    s_server.send(404, "application/json",
                  String("{\"available\":false,\"error\":\"") +
                      esp_err_to_name(error) + "\"}");
    return;
  }

  const esp_partition_t* partition = esp_partition_find_first(
      ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_COREDUMP, nullptr);
  if (partition == nullptr) {
    s_server.send(500, "text/plain", "Coredump partition not found");
    return;
  }

  size_t offset = address;
  if (address >= partition->address) {
    offset = address - partition->address;
  }
  if (offset > partition->size || size > partition->size - offset) {
    s_server.send(500, "text/plain", "Coredump image is outside its partition");
    return;
  }

  s_server.sendHeader("Content-Disposition",
                      "attachment; filename=plane-radar-coredump.bin");
  s_server.setContentLength(size);
  s_server.send(200, "application/octet-stream", "");

  uint8_t buffer[1024];
  size_t sent = 0;
  while (sent < size) {
    const size_t count = (size - sent < sizeof(buffer)) ? size - sent : sizeof(buffer);
    error = esp_partition_read(partition, offset + sent, buffer, count);
    if (error != ESP_OK) {
      PR_SERIAL.printf("[CoreDump] Failed reading image at %u: %s\n",
                       static_cast<unsigned>(sent), esp_err_to_name(error));
      return;
    }
    s_server.sendContent(reinterpret_cast<const char*>(buffer), count);
    sent += count;
  }
}

void handleGetStackStats() {
  JsonDocument doc;
  services::reboot_log::writeStackJson(doc.to<JsonObject>());
  String out;
  serializeJson(doc, out);
  s_server.send(200, "application/json", out);
}

void handleGetDetailedStats() {
  JsonDocument doc;
  
  // System stats
  uint32_t free_heap = esp_get_free_heap_size();
  uint32_t min_free_heap = esp_get_minimum_free_heap_size();
  doc["free_heap_kb"] = free_heap / 1024;
  doc["min_free_heap_kb"] = min_free_heap / 1024;
  doc["internal_free_heap_bytes"] =
      heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  doc["internal_largest_block_bytes"] =
      heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  doc["cpu_freq_mhz"] = getCpuFrequencyMhz();
  
  // Uptime
  doc["uptime_sec"] = (uint64_t)(millis() / 1000);
  
  // Reset reason
  esp_reset_reason_t reset_reason = esp_reset_reason();
  const char* reset_reason_str = "Unknown";
  switch (reset_reason) {
    case ESP_RST_POWERON: reset_reason_str = "Power-on"; break;
    case ESP_RST_EXT: reset_reason_str = "External"; break;
    case ESP_RST_SW: reset_reason_str = "Software"; break;
    case ESP_RST_PANIC: reset_reason_str = "Panic"; break;
    case ESP_RST_INT_WDT: reset_reason_str = "Interrupt WDT"; break;
    case ESP_RST_TASK_WDT: reset_reason_str = "Task WDT"; break;
    case ESP_RST_BROWNOUT: reset_reason_str = "Brownout"; break;
    case ESP_RST_SDIO: reset_reason_str = "SDIO"; break;
    default: reset_reason_str = "Other"; break;
  }
  doc["reset_reason"] = reset_reason_str;
  
  // WiFi
  int8_t rssi = WiFi.RSSI();
  doc["wifi_rssi"] = rssi;
  doc["wifi_channel"] = WiFi.channel();
  int32_t quality = 0;
  if (rssi >= -50) {
    quality = 100;
  } else if (rssi <= -100) {
    quality = 0;
  } else {
    quality = 2 * (rssi + 100);
  }
  doc["wifi_quality_percent"] = quality;
  
  // Task stats
  UBaseType_t task_count = uxTaskGetNumberOfTasks();
  doc["rtos_tasks"] = task_count;

  writeCpuLoadJson(doc);
  doc["max_free_heap_kb"] = heap_caps_get_total_size(MALLOC_CAP_8BIT) / 1024;
  
  // ADS-B stats
  auto adsb_stats = services::adsb::getStats();
  doc["adsb"]["total_requests"] = adsb_stats.total_http_requests;
  doc["adsb"]["successful_responses"] = adsb_stats.successful_http_responses;
  doc["adsb"]["successful_empty_responses"] = adsb_stats.successful_empty_responses;
  doc["adsb"]["consecutive_empty_responses"] = adsb_stats.consecutive_empty_responses;
  doc["adsb"]["consecutive_fetch_failures"] = adsb_stats.consecutive_fetch_failures;
  doc["adsb"]["http_errors"] = adsb_stats.http_errors;
  doc["adsb"]["protocol_errors"] = adsb_stats.protocol_errors;
  doc["adsb"]["json_errors"] = adsb_stats.json_parse_errors;
  doc["adsb"]["last_aircraft_count"] = adsb_stats.last_aircraft_count;
  doc["adsb"]["last_http_code"] = adsb_stats.last_http_code;
  doc["adsb"]["last_status_message"] = adsb_stats.last_status_message;
  doc["adsb"]["last_nonempty_response_ms"] = adsb_stats.last_nonempty_response_ms;
  doc["adsb"]["has_aircraft_snapshot"] = adsb_stats.has_aircraft_snapshot;
  doc["adsb"]["aircraft_snapshot_age_sec"] = adsb_stats.aircraft_snapshot_age_sec;
  doc["adsb"]["aircraft_snapshot_stale"] = services::adsb::isSnapshotStale(adsb_stats);
  if (adsb_stats.total_http_requests > 0) {
    float success_rate = (adsb_stats.successful_http_responses * 100.0f) / adsb_stats.total_http_requests;
    doc["adsb"]["success_rate_percent"] = (int32_t)success_rate;
  }
  
  // Aircraft stats
  doc["adsb"]["currently_tracked"] = adsb_stats.currently_tracked;
  doc["adsb"]["total_aircraft_tracked_since_boot"] = adsb_stats.total_aircraft_tracked_since_boot;
  doc["adsb"]["payload_bytes_total"] = (uint32_t)(services::adsb::totalPayloadBytes() / 1024);  // KB
  doc["adsb"]["payload_bytes_per_hr"] = services::adsb::payloadBytesPerHour() / 1024;  // KB/hr
  
  // --- Sensor readings ---
  
  // 1. Internal temperature sensor (ESP32 junction temperature)
  float temp_c = temperatureRead();
  float temp_f = (temp_c * 9.0f / 5.0f) + 32.0f;
  doc["sensors"]["temp_c"] = (int32_t)(temp_c * 10) / 10.0f;
  doc["sensors"]["temp_f"] = (int32_t)(temp_f * 10) / 10.0f;
  
  // 2. Battery voltage (ADC on GPIO 4, 1/3 divider for 6.6V max -> 3.3V input) - matches demo
  static esp_adc_cal_characteristics_t adc_chars;
  static bool adc_calibrated = false;
  if (!adc_calibrated) {
    adc1_config_channel_atten(ADC1_CHANNEL_3, ADC_ATTEN_DB_11);  // GPIO 4, full range
    esp_adc_cal_characterize(ADC_UNIT_1, ADC_ATTEN_DB_11, ADC_WIDTH_BIT_12, 1100, &adc_chars);
    adc_calibrated = true;
  }
  uint32_t adc_raw = adc1_get_raw(ADC1_CHANNEL_3);
  uint32_t adc_mv = esp_adc_cal_raw_to_voltage(adc_raw, &adc_chars);
  float battery_v = (adc_mv / 1000.0f) * 3.0f / 0.9945f;  // 3.0 divider + 0.9945 calibration offset from demo
  doc["sensors"]["battery_v"] = (int32_t)(battery_v * 100) / 100.0f;  // 2 decimal places
  
  // 3. RTC time drift (if RTC available, compare with system time)
  // TODO: Implement I2C RTC read and compare; for now estimate from system uptime
  
  // 4. Accelerometer (QMI8658C) pitch/roll - working Waveshare initialization
  float pitch_deg = 0, roll_deg = 0;
  uint8_t reg_scan[6] = {0, 0, 0, 0, 0, 0};
  uint8_t accel_addr = 0x6B;  // Official Waveshare address
  
  // Enable IMU power via TCA9554 GPIO expander pin 6
  waveshare_s3touch::tcaSet(config::kTca9554ImUPowerPin, true);
  delay(100);
  
  // Check if device responds
  Wire.beginTransmission(accel_addr);
  if (Wire.endTransmission() == 0) {
    // Waveshare working initialization sequence
    Wire.beginTransmission(accel_addr);
    Wire.write(0x02);  // CTRL1: enable 2MHz osc + auto address increment
    Wire.write(0x40);
    Wire.endTransmission();
    delay(10);
    
    Wire.beginTransmission(accel_addr);
    Wire.write(0x08);  // CTRL7: high-speed clock, full accel/gyro mode
    Wire.write(0x43);
    Wire.endTransmission();
    delay(10);
    
    Wire.beginTransmission(accel_addr);
    Wire.write(0x07);  // CTRL6: disable motion on demand
    Wire.write(0x00);
    Wire.endTransmission();
    delay(10);
    
    // Read first 6 registers for diagnostics
    for (int reg = 0; reg < 6; reg++) {
      Wire.beginTransmission(accel_addr);
      Wire.write(reg);
      if (Wire.endTransmission(false) == 0) {
        if (Wire.requestFrom((uint8_t)accel_addr, (uint8_t)1) == 1) {
          reg_scan[reg] = Wire.read();
        }
      }
      delay(2);
    }
    
    // Read accel data from 0x35 (AX_L) - 6 bytes
    Wire.beginTransmission(accel_addr);
    Wire.write(0x35);
    if (Wire.endTransmission(false) == 0) {
      if (Wire.requestFrom((uint8_t)accel_addr, (uint8_t)6) == 6) {
        int16_t ax = Wire.read() | (Wire.read() << 8);
        int16_t ay = Wire.read() | (Wire.read() << 8);
        int16_t az = Wire.read() | (Wire.read() << 8);
        
        float scale = 4.0f / 32768.0f;  // 4G range
        float ax_g = ax * scale;
        float ay_g = ay * scale;
        float az_g = az * scale;
        
        pitch_deg = atan2(ax_g, sqrt(ay_g*ay_g + az_g*az_g)) * 180.0f / M_PI;
        roll_deg = atan2(ay_g, sqrt(ax_g*ax_g + az_g*az_g)) * 180.0f / M_PI;
      }
    }
  }
  
  doc["sensors"]["accel_pitch_deg"] = (int32_t)(pitch_deg * 10) / 10.0f;
  doc["sensors"]["accel_roll_deg"] = (int32_t)(roll_deg * 10) / 10.0f;
  
  String out;
  serializeJson(doc, out);
  s_server.send(200, "application/json", out);
}

void handleGetEmergencyTest() {
  JsonDocument doc;
  doc["hex"] = ui::radarDisplayGetEmergencyTestHex();
  String out;
  serializeJson(doc, out);
  s_server.send(200, "application/json", out);
}

void handlePostEmergencyTest() {
  String hex = s_server.arg("hex");
  hex.trim();
  hex.toUpperCase();
  
  if (hex.length() == 0 || hex == "CLEAR") {
    ui::radarDisplaySetEmergencyTestHex("");
    s_server.send(200, "application/json", "{\"ok\":true,\"hex\":\"\"}");
  } else if (hex.length() == 6) {
    // Validate hex format (only hex digits)
    bool valid = true;
    for (size_t i = 0; i < hex.length(); ++i) {
      char c = hex[i];
      if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F'))) {
        valid = false;
        break;
      }
    }
    if (valid) {
      ui::radarDisplaySetEmergencyTestHex(hex.c_str());
      JsonDocument doc;
      doc["ok"] = true;
      doc["hex"] = hex;
      String out;
      serializeJson(doc, out);
      s_server.send(200, "application/json", out);
    } else {
      s_server.send(400, "application/json", "{\"error\":\"Invalid hex format\"}");
    }
  } else {
    s_server.send(400, "application/json", "{\"error\":\"Hex must be 6 characters\"}");
  }
}

void handleGetSystemStats() {
  JsonDocument doc;
  
  // Memory stats - just report free heap and minimum free heap
  uint32_t free_heap = esp_get_free_heap_size();
  uint32_t min_free_heap = esp_get_minimum_free_heap_size();
  doc["free_heap_kb"] = free_heap / 1024;
  doc["min_free_heap_kb"] = min_free_heap / 1024;
  
  // CPU frequency from runtime clock configuration
  doc["cpu_freq_mhz"] = getCpuFrequencyMhz();
  
  // Uptime (in seconds)
  doc["uptime_sec"] = (uint64_t)(millis() / 1000);
  
  // WiFi stats
  int8_t rssi = WiFi.RSSI();
  doc["wifi_rssi"] = rssi;
  int8_t channel = WiFi.channel();
  doc["wifi_channel"] = channel;
  
  // Signal quality percentage
  int32_t quality = 0;
  if (rssi >= -50) {
    quality = 100;
  } else if (rssi <= -100) {
    quality = 0;
  } else {
    quality = 2 * (rssi + 100);
  }
  doc["wifi_quality_percent"] = quality;

  writeCpuLoadJson(doc);

  auto adsb_stats = services::adsb::getStats();
  doc["adsb"]["total_requests"] = adsb_stats.total_http_requests;
  doc["adsb"]["successful_responses"] = adsb_stats.successful_http_responses;
  doc["adsb"]["successful_empty_responses"] = adsb_stats.successful_empty_responses;
  doc["adsb"]["consecutive_empty_responses"] = adsb_stats.consecutive_empty_responses;
  doc["adsb"]["consecutive_fetch_failures"] = adsb_stats.consecutive_fetch_failures;
  doc["adsb"]["http_errors"] = adsb_stats.http_errors;
  doc["adsb"]["protocol_errors"] = adsb_stats.protocol_errors;
  doc["adsb"]["json_errors"] = adsb_stats.json_parse_errors;
  doc["adsb"]["last_aircraft_count"] = adsb_stats.last_aircraft_count;
  doc["adsb"]["currently_tracked"] = adsb_stats.currently_tracked;
  doc["adsb"]["total_aircraft_tracked_since_boot"] = adsb_stats.total_aircraft_tracked_since_boot;
  doc["adsb"]["last_http_code"] = adsb_stats.last_http_code;
  doc["adsb"]["last_status_message"] = adsb_stats.last_status_message;
  doc["adsb"]["has_aircraft_snapshot"] = adsb_stats.has_aircraft_snapshot;
  doc["adsb"]["aircraft_snapshot_age_sec"] = adsb_stats.aircraft_snapshot_age_sec;
  doc["adsb"]["aircraft_snapshot_stale"] = services::adsb::isSnapshotStale(adsb_stats);
  
  String out;
  serializeJson(doc, out);
  s_server.send(200, "application/json", out);
}

struct OtaReleaseInfo {
  bool ok = false;
  String latest_tag;
  bool update_available = false;
  bool install_supported = false;
  String selected_asset_name;
  String selected_bin_url;
  String selected_sha256;
  bool sha256_available = false;
  bool filesystem_supported = false;
  String filesystem_asset_name;
  String filesystem_bin_url;
  String filesystem_sha256;
  bool filesystem_sha256_available = false;
};

String toLowerAsciiCopy(const String& value) {
  String out = value;
  for (size_t i = 0; i < out.length(); ++i) {
    out[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(out[i])));
  }
  return out;
}

String trimCopy(const String& value) {
  String out = value;
  out.trim();
  return out;
}

uint32_t readLe32(const uint8_t* data) {
  return static_cast<uint32_t>(data[0]) |
         (static_cast<uint32_t>(data[1]) << 8) |
         (static_cast<uint32_t>(data[2]) << 16) |
         (static_cast<uint32_t>(data[3]) << 24);
}

// Distinguishes a real app image from a merged/factory image: an app image
// carries the esp_app_desc magic word at offset 0x20; a merged image starts
// with the bootloader (also magic byte 0xE9) but has no descriptor there.
constexpr size_t kAppDescOffset = 0x20;
constexpr uint32_t kAppDescMagicWord = 0xABCD5432;

bool firmwareHeaderLooksValid(const uint8_t* head, size_t head_len) {
  if (head == nullptr || head_len < 1) {
    return false;
  }
  if (head[0] != 0xE9) {
    return false;
  }
  if (head_len >= kAppDescOffset + 4 && readLe32(&head[kAppDescOffset]) != kAppDescMagicWord) {
    return false;
  }
  return true;
}

size_t otaAppPartitionSize() {
  const esp_partition_t* next = esp_ota_get_next_update_partition(nullptr);
  return next != nullptr ? static_cast<size_t>(next->size) : 0;
}

bool stageRouteCacheBackupForFsUpdate(String* out_error) {
  services::PersistentStorageLock lock;
  if (!LittleFS.begin(false)) {
    return true;
  }

  Preferences prefs;
  if (!prefs.begin(kAdsbPrefsNamespace, false)) {
    if (out_error != nullptr) {
      *out_error = "Failed to open ADS-B preferences for cache backup.";
    }
    return false;
  }

  if (!LittleFS.exists(kRoutePersistentPath)) {
    prefs.remove(kRouteCacheBackupKey);
    prefs.end();
    return true;
  }

  File f = LittleFS.open(kRoutePersistentPath, "r");
  if (!f) {
    prefs.end();
    if (out_error != nullptr) {
      *out_error = "Failed to read route cache before FS update.";
    }
    return false;
  }

  const size_t file_size = static_cast<size_t>(f.size());
  if (file_size == 0) {
    f.close();
    prefs.remove(kRouteCacheBackupKey);
    prefs.end();
    return true;
  }
  if (file_size > kRouteCacheBackupMaxBytes) {
    f.close();
    prefs.end();
    if (out_error != nullptr) {
      *out_error = "Route cache too large to preserve during filesystem update.";
    }
    return false;
  }

  std::vector<uint8_t> bytes(file_size);
  const size_t read_len = f.read(bytes.data(), file_size);
  f.close();
  if (read_len != file_size) {
    prefs.end();
    if (out_error != nullptr) {
      *out_error = "Failed to read complete route cache before FS update.";
    }
    return false;
  }

  const size_t wrote = prefs.putBytes(kRouteCacheBackupKey, bytes.data(), bytes.size());
  prefs.end();
  if (wrote != bytes.size()) {
    if (out_error != nullptr) {
      *out_error = "Failed to stage route cache backup in NVS.";
    }
    return false;
  }
  return true;
}

bool isHex64(const String& value) {
  if (value.length() != 64) {
    return false;
  }
  for (size_t i = 0; i < value.length(); ++i) {
    const char c = value[i];
    const bool digit = (c >= '0' && c <= '9');
    const bool lower = (c >= 'a' && c <= 'f');
    const bool upper = (c >= 'A' && c <= 'F');
    if (!digit && !lower && !upper) {
      return false;
    }
  }
  return true;
}

String normalizeVersionTag(const String& tag) {
  String out = trimCopy(tag);
  while (out.length() > 0 && (out[0] == 'v' || out[0] == 'V')) {
    out.remove(0, 1);
  }
  out.trim();
  return out;
}

bool readSkippedOtaVersion(String* out_version, String* out_error) {
  if (out_version == nullptr) {
    if (out_error != nullptr) {
      *out_error = "internal: null skipped-version output";
    }
    return false;
  }
  services::PersistentStorageLock lock;
  Preferences prefs;
  if (!prefs.begin(kOtaPrefsNamespace, false)) {
    if (out_error != nullptr) {
      *out_error = "failed to open OTA preferences";
    }
    return false;
  }
  *out_version = prefs.getString(kOtaSkippedVersionKey, "");
  prefs.end();
  return true;
}

bool httpGetText(const String& url, String* body, String* error) {
  if (body == nullptr) {
    if (error != nullptr) {
      *error = "internal: null output buffer";
    }
    return false;
  }

  services::PersistentStorageLock lock;
  WiFiClientSecure client;
  client.setInsecure();

  HTTPClient http;
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  if (!http.begin(client, url)) {
    if (error != nullptr) {
      *error = "http begin failed";
    }
    return false;
  }

  http.addHeader("User-Agent", "ESP32-Plane-Radar-OTA");
  const int code = http.GET();
  if (code != HTTP_CODE_OK) {
    if (error != nullptr) {
      *error = "http " + String(code);
    }
    http.end();
    return false;
  }

  *body = http.getString();
  http.end();
  return true;
}

bool parseSha256Manifest(const String& manifest_text,
                         const String& expected_filename,
                         String* out_sha256) {
  if (out_sha256 == nullptr) {
    return false;
  }

  const String expected_lower = toLowerAsciiCopy(expected_filename);

  int start = 0;
  while (start < static_cast<int>(manifest_text.length())) {
    int end = manifest_text.indexOf('\n', start);
    if (end < 0) {
      end = static_cast<int>(manifest_text.length());
    }

    String line = manifest_text.substring(start, end);
    line.trim();
    if (line.endsWith("\r")) {
      line.remove(line.length() - 1);
    }

    if (line.length() >= 64) {
      String hash = line.substring(0, 64);
      if (isHex64(hash)) {
        String tail = "";
        if (line.length() > 64) {
          tail = line.substring(64);
          tail.trim();
          if (tail.startsWith("*")) {
            tail.remove(0, 1);
            tail.trim();
          }
        }

        if (tail.length() == 0 ||
            toLowerAsciiCopy(tail).indexOf(expected_lower) >= 0) {
          *out_sha256 = toLowerAsciiCopy(hash);
          return true;
        }
      }
    }

    start = end + 1;
  }

  return false;
}

bool fetchLatestOtaReleaseInfo(OtaReleaseInfo* info, String* error) {
  if (info == nullptr) {
    if (error != nullptr) {
      *error = "internal: null release info";
    }
    return false;
  }

  String response;
  if (!httpGetText(kOtaGitHubLatestReleaseApi, &response, error)) {
    return false;
  }

  JsonDocument doc;
  DeserializationError parse_err = deserializeJson(doc, response);
  if (parse_err) {
    if (error != nullptr) {
      *error = String("json parse failed: ") + parse_err.c_str();
    }
    return false;
  }

  info->ok = true;
  info->latest_tag = doc["tag_name"] | "";
  info->update_available = normalizeVersionTag(info->latest_tag) !=
                           normalizeVersionTag(String(PLANE_RADAR_VERSION));

  JsonArray assets = doc["assets"].as<JsonArray>();
  if (assets.isNull()) {
    return true;
  }

  auto select_asset = [&](bool filesystem, String* selected_name,
                          String* selected_url) {
    int best_score = -1;
    for (JsonObject asset : assets) {
      const String name = asset["name"] | "";
      const String url = asset["browser_download_url"] | "";
      if (name.length() == 0 || url.length() == 0) {
        continue;
      }

      const String lname = toLowerAsciiCopy(name);
      if (!lname.endsWith(".bin") ||
          lname.indexOf("merged") >= 0 ||
          lname.indexOf("factory") >= 0) {
        continue;
      }
      const bool is_filesystem = lname.indexOf("littlefs") >= 0 ||
                                 lname.indexOf("filesystem") >= 0;
      if (is_filesystem != filesystem) {
        continue;
      }

      int score = 5;
      if (lname.indexOf(kOtaBoardToken) >= 0) {
        score += 20;
      }
      if (filesystem && lname.indexOf("littlefs") >= 0) {
        score += 20;
      } else if (filesystem) {
        score += 10;
      } else if (lname.indexOf("app") >= 0) {
        score += 15;
      }
      if (score > best_score) {
        best_score = score;
        *selected_name = name;
        *selected_url = url;
      }
    }
    return best_score >= 0;
  };

  auto find_sha256 = [&](const String& target_name, String* out_sha,
                         bool* out_available) {
    const String target_lower = toLowerAsciiCopy(target_name);
    String sha_asset_url;
    int sha_score = -1;
    for (JsonObject asset : assets) {
      const String name = asset["name"] | "";
      const String url = asset["browser_download_url"] | "";
      const String lname = toLowerAsciiCopy(name);
      if (lname.length() == 0 || url.length() == 0 ||
          lname.indexOf("sha256") < 0) {
        continue;
      }

      int score = 1;
      if (lname.indexOf(target_lower) >= 0) {
        score += 20;
      }
      if (lname.endsWith(".sha256")) {
        score += 5;
      }
      if (score > sha_score) {
        sha_score = score;
        sha_asset_url = url;
      }
    }

    if (sha_asset_url.length() == 0) {
      return;
    }
    String manifest_text;
    String sha_error;
    if (!httpGetText(sha_asset_url, &manifest_text, &sha_error)) {
      return;
    }
    String parsed_sha;
    if (parseSha256Manifest(manifest_text, target_name, &parsed_sha)) {
      *out_sha = parsed_sha;
      *out_available = true;
    }
  };

  if (select_asset(false, &info->selected_asset_name,
                   &info->selected_bin_url)) {
    info->install_supported = true;
    find_sha256(info->selected_asset_name, &info->selected_sha256,
                &info->sha256_available);
  }
  if (select_asset(true, &info->filesystem_asset_name,
                   &info->filesystem_bin_url)) {
    info->filesystem_supported = true;
    find_sha256(info->filesystem_asset_name, &info->filesystem_sha256,
                &info->filesystem_sha256_available);
  }

  return true;
}

String sha256HexFromDigest(const uint8_t digest[32]) {
  char hex[65];
  for (size_t i = 0; i < 32; ++i) {
    snprintf(hex + (i * 2), 3, "%02x", digest[i]);
  }
  hex[64] = '\0';
  return String(hex);
}

class LittleFsRemountGuard {
 public:
  explicit LittleFsRemountGuard(bool active) : active_(active) {}
  ~LittleFsRemountGuard() {
    if (!active_) {
      return;
    }
    services::PersistentStorageLock lock;
    if (!LittleFS.begin(false)) {
      PR_SERIAL.println("[OTA] LittleFS remount failed after update error");
    }
  }

  void keepUnmounted() { active_ = false; }

 private:
  bool active_;
};

bool installBinaryFromUrl(const String& url,
                          uint8_t update_command,
                          const String& expected_sha256,
                          bool verify_sha256,
                          size_t* out_bytes,
                          String* out_computed_sha256,
                          String* out_error) {
  if (url.length() == 0) {
    if (out_error != nullptr) {
      *out_error = "empty update image url";
    }
    return false;
  }

  const bool filesystem_update = update_command == U_SPIFFS;
  if (filesystem_update) {
    String backup_error;
    if (!stageRouteCacheBackupForFsUpdate(&backup_error)) {
      if (out_error != nullptr) {
        *out_error = backup_error.length() > 0
                         ? backup_error
                         : "Failed to preserve route cache before filesystem update.";
      }
      return false;
    }
    services::PersistentStorageLock lock;
    LittleFS.end();
  }
  LittleFsRemountGuard remount_guard(filesystem_update);

  services::PersistentStorageLock lock;
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  if (!http.begin(client, url)) {
    if (out_error != nullptr) {
      *out_error = "http begin failed";
    }
    return false;
  }

  http.addHeader("User-Agent", "ESP32-Plane-Radar-OTA");
  const int code = http.GET();
  if (code != HTTP_CODE_OK) {
    if (out_error != nullptr) {
      *out_error = "http " + String(code);
    }
    http.end();
    return false;
  }

  int remaining = http.getSize();
  const size_t update_size = (remaining > 0) ? static_cast<size_t>(remaining)
                                             : static_cast<size_t>(UPDATE_SIZE_UNKNOWN);
  const bool update_started =
      filesystem_update
          ? Update.begin(update_size, update_command, -1, LOW,
                         kLittleFsPartitionLabel)
          : Update.begin(update_size, update_command);
  if (!update_started) {
    if (out_error != nullptr) {
      *out_error = "OTA start failed (error " + String(Update.getError()) + ")";
    }
    http.end();
    return false;
  }

  mbedtls_sha256_context sha_ctx;
  mbedtls_sha256_init(&sha_ctx);
  mbedtls_sha256_starts_ret(&sha_ctx, 0);

  WiFiClient* stream = http.getStreamPtr();
  uint8_t buffer[1024];
  size_t total_written = 0;

  while (http.connected() && (remaining > 0 || remaining == -1)) {
    const size_t available = stream->available();
    if (available == 0) {
      delay(1);
      continue;
    }

    const size_t to_read = (available > sizeof(buffer)) ? sizeof(buffer) : available;
    const int read_len = stream->readBytes(buffer, to_read);
    if (read_len <= 0) {
      continue;
    }

    if (Update.write(buffer, static_cast<size_t>(read_len)) !=
        static_cast<size_t>(read_len)) {
      if (out_error != nullptr) {
        *out_error = "OTA write failed (error " + String(Update.getError()) + ")";
      }
      mbedtls_sha256_free(&sha_ctx);
      http.end();
      Update.abort();
      return false;
    }

    mbedtls_sha256_update_ret(&sha_ctx, buffer, static_cast<size_t>(read_len));
    total_written += static_cast<size_t>(read_len);

    if (remaining > 0) {
      remaining -= read_len;
    }
  }

  uint8_t digest[32];
  mbedtls_sha256_finish_ret(&sha_ctx, digest);
  mbedtls_sha256_free(&sha_ctx);
  const String actual_sha256 = sha256HexFromDigest(digest);

  if (out_computed_sha256 != nullptr) {
    *out_computed_sha256 = actual_sha256;
  }

  if (verify_sha256 && expected_sha256.length() > 0) {
    if (actual_sha256 != toLowerAsciiCopy(expected_sha256)) {
      if (out_error != nullptr) {
        *out_error = "sha256 mismatch";
      }
      http.end();
      Update.abort();
      return false;
    }
  }

  if (total_written == 0) {
    if (out_error != nullptr) {
      *out_error = "download returned no firmware data";
    }
    http.end();
    Update.abort();
    return false;
  }

  if (!Update.end(true)) {
    if (out_error != nullptr) {
      *out_error = "OTA finalize failed (error " + String(Update.getError()) + ")";
    }
    http.end();
    return false;
  }

  http.end();
  if (filesystem_update) {
    remount_guard.keepUnmounted();
  }
  if (out_bytes != nullptr) {
    *out_bytes = total_written;
  }
  return true;
}

void handleGetOtaLatest() {
  OtaReleaseInfo info;
  String error;
  bool ok = fetchLatestOtaReleaseInfo(&info, &error);
  services::web::OtaUpdateStatus status = {};
  if (ok) {
    String skipped_version;
    ok = readSkippedOtaVersion(&skipped_version, &error);
    if (ok) {
      status.checked = true;
      strlcpy(status.current_version, PLANE_RADAR_VERSION,
              sizeof(status.current_version));
      strlcpy(status.latest_version, info.latest_tag.c_str(),
              sizeof(status.latest_version));
      status.update_available = info.update_available;
      status.install_supported =
          info.install_supported && info.filesystem_supported;
      status.skipped = info.update_available &&
                       normalizeVersionTag(skipped_version) ==
                           normalizeVersionTag(info.latest_tag);
      portENTER_CRITICAL(&s_ota_status_mux);
      s_ota_status = status;
      portEXIT_CRITICAL(&s_ota_status_mux);
    }
  }

  JsonDocument doc;
  doc["ok"] = ok;
  doc["currentVersion"] = PLANE_RADAR_VERSION;
  if (!ok) {
    doc["error"] = error;
  }
  doc["latestVersion"] = info.latest_tag;
  doc["updateAvailable"] = info.update_available;
  doc["installSupported"] = info.install_supported &&
                            info.filesystem_supported;
  doc["filesystemSupported"] = info.filesystem_supported;
  doc["assetName"] = info.selected_asset_name;
  doc["filesystemAssetName"] = info.filesystem_asset_name;
  doc["sha256Available"] = info.sha256_available;
  doc["filesystemSha256Available"] = info.filesystem_sha256_available;
  doc["skipped"] = status.skipped;

  if (!info.install_supported || !info.filesystem_supported) {
    doc["message"] =
        "Latest release must include both the board app image and littlefs image.";
  }

  String out;
  serializeJson(doc, out);
  s_server.send(ok ? 200 : 502, "application/json", out);
}

void handlePostOtaLatestInstall() {
  bool verify_sha256 = true;
  JsonDocument req;
  const String body = s_server.arg("plain");
  if (body.length() > 0 && !deserializeJson(req, body)) {
    verify_sha256 = req["verifySha256"].as<bool>();
  }

  String install_error;
  char error[160] = {};
  size_t app_bytes = 0;
  size_t filesystem_bytes = 0;
  const bool installed = services::web::installLatestRelease(
      verify_sha256, &app_bytes, &filesystem_bytes, error, sizeof(error));
  install_error = error;

  JsonDocument doc;
  doc["ok"] = installed;
  const services::web::OtaUpdateStatus status =
      services::web::otaUpdateStatus();
  doc["latestVersion"] = status.latest_version;
  doc["firmwareBytes"] = static_cast<uint32_t>(app_bytes);
  doc["filesystemBytes"] = static_cast<uint32_t>(filesystem_bytes);
  doc["verifyRequested"] = verify_sha256;
  doc["rebootRequired"] = installed;

  if (!installed) {
    doc["error"] = install_error;
    String out;
    serializeJson(doc, out);
    s_server.send(500, "application/json", out);
    return;
  }

  doc["message"] =
      "Firmware and LittleFS installed. Restart device to finish the update.";

  String out;
  serializeJson(doc, out);
  s_server.send(200, "application/json", out);
}

void handlePostOtaLatestSkip() {
  JsonDocument req;
  const String body = s_server.arg("plain");
  if (body.length() == 0 || deserializeJson(req, body)) {
    s_server.send(400, "application/json",
                  "{\"ok\":false,\"error\":\"invalid request\"}");
    return;
  }

  const String version = req["version"] | "";
  char error[128] = {};
  const bool skipped =
      services::web::skipOtaUpdate(version.c_str(), error, sizeof(error));
  JsonDocument response;
  response["ok"] = skipped;
  if (!skipped) {
    response["error"] = error;
  }
  String out;
  serializeJson(response, out);
  s_server.send(skipped ? 200 : 400, "application/json", out);
}

// App-only OTA upload: rejects merged/factory images so a bad partition-size
// match (or the huge blocking filesystem erase) can never brick the write.
// Filesystem updates are a separate endpoint (see handleFsUploadData below).
void handleOtaUploadData() {
  HTTPUpload& upload = s_server.upload();

  if (upload.status == UPLOAD_FILE_START) {
    s_ota_upload_in_progress = true;
    s_ota_upload_success = false;
    s_ota_upload_bytes = 0;
    s_ota_upload_error = "";
    s_ota_upload_header_checked = false;

    const String filename = upload.filename;
    if (!filename.endsWith(".bin")) {
      s_ota_upload_error = "Firmware file must be a .bin image";
      return;
    }
    const String lower_name = toLowerAsciiCopy(filename);
    if (lower_name.indexOf("merged") >= 0 || lower_name.indexOf("factory") >= 0) {
      s_ota_upload_error =
          "This looks like a merged/factory image. Upload the app-only .bin "
          "(use the Filesystem update below for littlefs.bin).";
      return;
    }

    s_ota_upload_expected_sha256 = toLowerAsciiCopy(trimCopy(s_server.arg("sha256")));
    if (s_ota_upload_expected_sha256.length() > 0 && !isHex64(s_ota_upload_expected_sha256)) {
      s_ota_upload_error = "Invalid SHA256 format (expected 64 hex chars)";
      return;
    }

    mbedtls_sha256_init(&s_ota_upload_sha_ctx);
    mbedtls_sha256_starts_ret(&s_ota_upload_sha_ctx, 0);
    s_ota_upload_sha_active = true;

    if (!Update.begin(UPDATE_SIZE_UNKNOWN, U_FLASH)) {
      s_ota_upload_error = "OTA start failed (error " + String(Update.getError()) + ")";
      mbedtls_sha256_free(&s_ota_upload_sha_ctx);
      s_ota_upload_sha_active = false;
      return;
    }
  } else if (upload.status == UPLOAD_FILE_WRITE) {
    if (s_ota_upload_error.length() > 0) {
      return;
    }

    if (!s_ota_upload_header_checked) {
      s_ota_upload_header_checked = true;
      if (!firmwareHeaderLooksValid(upload.buf, upload.currentSize)) {
        s_ota_upload_error =
            "Firmware header invalid — expected an app image, not a merged/factory image.";
        Update.abort();
        return;
      }
    }

    if (Update.write(upload.buf, upload.currentSize) != upload.currentSize) {
      s_ota_upload_error = "OTA write failed (error " + String(Update.getError()) + ")";
      return;
    }

    if (s_ota_upload_sha_active) {
      mbedtls_sha256_update_ret(&s_ota_upload_sha_ctx,
                                upload.buf,
                                static_cast<size_t>(upload.currentSize));
    }
    s_ota_upload_bytes += static_cast<size_t>(upload.currentSize);
  } else if (upload.status == UPLOAD_FILE_END) {
    if (s_ota_upload_error.length() == 0) {
      const size_t partition_size = otaAppPartitionSize();
      if (partition_size > 0 && upload.totalSize > partition_size) {
        s_ota_upload_error = "Firmware image is larger than the OTA app partition.";
        Update.abort();
      }
    }

    if (s_ota_upload_sha_active) {
      if (s_ota_upload_error.length() == 0) {
        uint8_t digest[32];
        mbedtls_sha256_finish_ret(&s_ota_upload_sha_ctx, digest);
        const String actual_sha = sha256HexFromDigest(digest);
        if (s_ota_upload_expected_sha256.length() > 0 &&
            actual_sha != s_ota_upload_expected_sha256) {
          s_ota_upload_error = "SHA256 mismatch";
          Update.abort();
        }
      }
      mbedtls_sha256_free(&s_ota_upload_sha_ctx);
      s_ota_upload_sha_active = false;
    }

    if (s_ota_upload_error.length() == 0) {
      if (Update.end(true)) {
        s_ota_upload_success = true;
      } else {
        s_ota_upload_error = "OTA finalize failed (error " + String(Update.getError()) + ")";
      }
    }
    s_ota_upload_in_progress = false;
  } else if (upload.status == UPLOAD_FILE_ABORTED) {
    Update.abort();
    if (s_ota_upload_sha_active) {
      mbedtls_sha256_free(&s_ota_upload_sha_ctx);
      s_ota_upload_sha_active = false;
    }
    s_ota_upload_in_progress = false;
    s_ota_upload_success = false;
    s_ota_upload_error = "OTA upload aborted";
  }
}

void handlePostOtaUpload() {
  if (s_ota_upload_in_progress) {
    s_server.send(409, "application/json",
                  "{\"ok\":false,\"error\":\"upload in progress\"}");
    return;
  }

  JsonDocument doc;
  doc["ok"] = s_ota_upload_success;
  doc["bytes"] = static_cast<uint32_t>(s_ota_upload_bytes);

  if (s_ota_upload_success) {
    doc["rebootRequired"] = true;
    doc["message"] = "Firmware uploaded. Restart device to boot new firmware.";
  } else {
    doc["error"] =
        s_ota_upload_error.length() > 0 ? s_ota_upload_error : "OTA upload failed";
  }

  String out;
  serializeJson(doc, out);
  s_server.send(s_ota_upload_success ? 200 : 400, "application/json", out);

  // Clear one-shot result so stale status is not reused by subsequent requests.
  s_ota_upload_success = false;
  s_ota_upload_bytes = 0;
  s_ota_upload_error = "";
  s_ota_upload_expected_sha256 = "";
}

// Filesystem-only OTA upload: plain littlefs.bin written straight to the
// SPIFFS/LittleFS partition. Kept separate from firmware so a firmware-only
// update never has to erase/write the (much larger) filesystem partition.
void handleFsUploadData() {
  HTTPUpload& upload = s_server.upload();

  if (upload.status == UPLOAD_FILE_START) {
    s_fs_upload_in_progress = true;
    s_fs_upload_success = false;
    s_fs_upload_bytes = 0;
    s_fs_upload_error = "";
    s_fs_upload_route_cache_backup_staged = false;

    const String filename = upload.filename;
    if (!filename.endsWith(".bin")) {
      s_fs_upload_error = "Filesystem file must be a .bin image (littlefs.bin)";
      return;
    }
    const String lower_name = toLowerAsciiCopy(filename);
    if (lower_name.indexOf("merged") >= 0 || lower_name.indexOf("factory") >= 0) {
      s_fs_upload_error = "This looks like a merged/factory image. Upload a plain littlefs.bin.";
      return;
    }

    String backup_error;
    if (!stageRouteCacheBackupForFsUpdate(&backup_error)) {
      s_fs_upload_error =
          backup_error.length() > 0 ? backup_error : "Failed to stage route-cache backup";
      return;
    }
    s_fs_upload_route_cache_backup_staged = true;

    {
      services::PersistentStorageLock lock;
      LittleFS.end();
    }
    if (!Update.begin(UPDATE_SIZE_UNKNOWN, U_SPIFFS, -1, LOW,
                      kLittleFsPartitionLabel)) {
      s_fs_upload_error = "FS OTA start failed (error " + String(Update.getError()) + ")";
      return;
    }
  } else if (upload.status == UPLOAD_FILE_WRITE) {
    if (s_fs_upload_error.length() > 0) {
      return;
    }
    if (Update.write(upload.buf, upload.currentSize) != upload.currentSize) {
      s_fs_upload_error = "FS OTA write failed (error " + String(Update.getError()) + ")";
      return;
    }
    s_fs_upload_bytes += static_cast<size_t>(upload.currentSize);
  } else if (upload.status == UPLOAD_FILE_END) {
    if (s_fs_upload_error.length() == 0) {
      if (Update.end(true)) {
        s_fs_upload_success = true;
      } else {
        s_fs_upload_error = "FS OTA finalize failed (error " + String(Update.getError()) + ")";
      }
    }
    s_fs_upload_in_progress = false;
  } else if (upload.status == UPLOAD_FILE_ABORTED) {
    Update.abort();
    s_fs_upload_in_progress = false;
    s_fs_upload_success = false;
    s_fs_upload_error = "Filesystem upload aborted";
  }
}

void handlePostFsUpload() {
  if (s_fs_upload_in_progress) {
    s_server.send(409, "application/json",
                  "{\"ok\":false,\"error\":\"upload in progress\"}");
    return;
  }

  JsonDocument doc;
  doc["ok"] = s_fs_upload_success;
  doc["bytes"] = static_cast<uint32_t>(s_fs_upload_bytes);
  doc["preservedRouteCacheBackup"] = s_fs_upload_route_cache_backup_staged;

  if (s_fs_upload_success) {
    doc["rebootRequired"] = true;
    doc["message"] = "Filesystem uploaded. Restart device to remount web assets.";
  } else {
    doc["error"] =
        s_fs_upload_error.length() > 0 ? s_fs_upload_error : "Filesystem upload failed";
  }

  String out;
  serializeJson(doc, out);
  s_server.send(s_fs_upload_success ? 200 : 400, "application/json", out);

  s_fs_upload_success = false;
  s_fs_upload_bytes = 0;
  s_fs_upload_error = "";
  s_fs_upload_route_cache_backup_staged = false;
}

void handleRestart() {
  services::reboot_log::notePlannedRestart("portal_restart");
  s_server.send(200, "application/json", "{\"ok\":true}");
  delay(300);
  esp_restart();
}

void handleWifiReset() {
  services::reboot_log::notePlannedRestart("wifi_reset");
  s_server.send(200, "application/json", "{\"ok\":true}");
  delay(300);
  wifiEraseCredentialsAndReboot();
}

void handleDeviceReset() {
  services::reboot_log::notePlannedRestart("device_reset");
  s_server.send(200, "application/json", "{\"ok\":true}");
  delay(300);
  wifiResetCredentialsAndReboot();
}

void handleGetAircraft() {
  services::adsb::Aircraft list[services::adsb::kMaxAircraft];
  size_t count = 0;
  services::adsb::copyAircraftSnapshot(list, services::adsb::kMaxAircraft, &count);

  JsonDocument doc;
  JsonArray arr = doc["aircraft"].to<JsonArray>();
  for (size_t i = 0; i < count; ++i) {
    const auto& ac = list[i];
    JsonObject o = arr.add<JsonObject>();
    o["callsign"] = ac.callsign;
    o["hex"] = ac.hex;
    o["dep"] = ac.dep_icao;
    o["dest"] = ac.dest_icao;
    const char* q = "unknown";
    if (ac.route_quality == services::adsb::RouteQuality::kConfirmed) {
      q = "confirmed";
    } else if (ac.route_quality == services::adsb::RouteQuality::kInferred) {
      q = "inferred";
    } else if (ac.route_quality == services::adsb::RouteQuality::kInvalid) {
      q = "invalid";
    } else if (ac.route_quality == services::adsb::RouteQuality::kError) {
      q = "error";
    } else if (ac.route_quality == services::adsb::RouteQuality::kNotFound) {
      q = "not_found";
    } else if (ac.route_quality == services::adsb::RouteQuality::kDistanceRejected) {
      q = "distance_rejected";
    }
    o["quality"] = q;
    o["alt"] = ac.alt_ft;
    o["gs"] = ac.gs_knots;
  }

  String out;
  out += "{\"aircraft\":[\n";
  for (size_t i = 0; i < count; ++i) {
    if (i > 0) out += ",\n";
    String ac_json;
    serializeJson(arr[i], ac_json);
    out += ac_json;
  }
  out += "\n]}";
  s_server.send(200, "application/json", out);
}

void registerRoutes() {
  s_server.on("/", HTTP_GET, [] { serveFile("/index.html"); });
  s_server.on("/radar", HTTP_GET, [] { serveFile("/radar.html"); });
  s_server.on("/history", HTTP_GET, [] { serveFile("/history.html"); });
  s_server.on("/locs", HTTP_GET, [] { serveFile("/locs.html"); });
  s_server.on("/briefing", HTTP_GET, [] { serveFile("/briefing.html"); });
  s_server.on("/metar", HTTP_GET, [] { serveFile("/metar.html"); });
  s_server.on("/device", HTTP_GET, [] { serveFile("/device.html"); });
  s_server.on("/radar.css", HTTP_GET, [] { serveFile("/radar.css"); });
  s_server.on("/radar.js", HTTP_GET, [] { serveFile("/radar.js"); });
  s_server.on("/history.js", HTTP_GET, [] { serveFile("/history.js"); });
  s_server.on("/locs.js", HTTP_GET, [] { serveFile("/locs.js"); });
  s_server.on("/briefing.js", HTTP_GET, [] { serveFile("/briefing.js"); });
  s_server.on("/metar.js", HTTP_GET, [] { serveFile("/metar.js"); });
  s_server.on("/device.js", HTTP_GET, [] { serveFile("/device.js"); });

  s_server.on("/api/radar", HTTP_GET, handleGetRadar);
  s_server.on("/api/radar", HTTP_POST, handlePostRadar);
  s_server.on("/api/metar/config", HTTP_GET, handleGetMetarConfig);
  s_server.on("/api/metar/config", HTTP_POST, handlePostMetarConfig);
  s_server.on("/api/metar/history", HTTP_GET, handleGetMetarHistory);
  s_server.on("/api/metar/airport", HTTP_GET, handleGetMetarAirport);
  s_server.on("/api/metar/nearby", HTTP_GET, handleGetNearbyMetars);
  s_server.on("/api/metar/refresh", HTTP_POST, handlePostMetarRefresh);
  s_server.on("/api/metar/refresh/status", HTTP_GET,
              handleGetMetarRefreshStatus);
  s_server.on("/api/aircraft", HTTP_GET, handleGetAircraft);
  s_server.on("/api/history", HTTP_GET, handleGetHistory);
  s_server.on("/api/history/clear", HTTP_POST, handleClearHistory);
  s_server.on("/api/briefing", HTTP_GET, handleGetBriefing);
  s_server.on("/api/briefing/refresh", HTTP_POST, handlePostBriefingRefresh);
  s_server.on("/api/locations", HTTP_GET, handleGetLocations);
  s_server.on("/api/locations", HTTP_POST, handlePostLocations);
  s_server.on("/api/adsb/settings", HTTP_GET, handleGetAdsbSettings);
  s_server.on("/api/adsb/settings", HTTP_POST, handlePostAdsbSettings);
  s_server.on("/api/device", HTTP_GET, handleGetDevice);
  s_server.on("/api/reboot-log", HTTP_GET, handleGetRebootLog);
  s_server.on("/api/core-dump", HTTP_GET, handleGetCoreDump);
  s_server.on("/api/core-dump/status", HTTP_GET, handleGetCoreDumpStatus);
  s_server.on("/api/system/stats", HTTP_GET, handleGetSystemStats);
  s_server.on("/api/system/detailed-stats", HTTP_GET, handleGetDetailedStats);
  s_server.on("/api/system/stack-stats", HTTP_GET, handleGetStackStats);
  s_server.on("/api/emergency/test", HTTP_GET, handleGetEmergencyTest);
  s_server.on("/api/emergency/test", HTTP_POST, handlePostEmergencyTest);
  s_server.on("/api/ota/latest", HTTP_GET, handleGetOtaLatest);
  s_server.on("/api/ota/latest/install", HTTP_POST, handlePostOtaLatestInstall);
  s_server.on("/api/ota/latest/skip", HTTP_POST, handlePostOtaLatestSkip);
  s_server.on("/api/ota/upload", HTTP_POST, handlePostOtaUpload, handleOtaUploadData);
  s_server.on("/api/ota/uploadfs", HTTP_POST, handlePostFsUpload, handleFsUploadData);
  s_server.on("/api/restart", HTTP_POST, handleRestart);
  s_server.on("/api/wifi/reset", HTTP_POST, handleWifiReset);
  s_server.on("/api/device/reset", HTTP_POST, handleDeviceReset);
  s_server.onNotFound([] { s_server.send(404, "text/plain", "Not found"); });
}

}  // namespace

bool refreshOtaUpdateStatus(OtaUpdateStatus* out, char* error,
                            size_t error_capacity) {
  if (out == nullptr) {
    if (error != nullptr && error_capacity > 0) {
      strlcpy(error, "null update status output", error_capacity);
    }
    return false;
  }

  OtaReleaseInfo info;
  String error_text;
  if (!fetchLatestOtaReleaseInfo(&info, &error_text)) {
    if (error != nullptr && error_capacity > 0) {
      strlcpy(error, error_text.c_str(), error_capacity);
    }
    return false;
  }

  String skipped_version;
  if (!readSkippedOtaVersion(&skipped_version, &error_text)) {
    if (error != nullptr && error_capacity > 0) {
      strlcpy(error, error_text.c_str(), error_capacity);
    }
    return false;
  }

  OtaUpdateStatus status = {};
  status.checked = true;
  strlcpy(status.current_version, PLANE_RADAR_VERSION,
          sizeof(status.current_version));
  strlcpy(status.latest_version, info.latest_tag.c_str(),
          sizeof(status.latest_version));
  status.update_available = info.update_available;
  status.install_supported =
      info.install_supported && info.filesystem_supported;
  status.skipped = info.update_available &&
                   normalizeVersionTag(skipped_version) ==
                       normalizeVersionTag(info.latest_tag);

  portENTER_CRITICAL(&s_ota_status_mux);
  s_ota_status = status;
  portEXIT_CRITICAL(&s_ota_status_mux);
  *out = status;
  if (error != nullptr && error_capacity > 0) {
    error[0] = '\0';
  }
  return true;
}

OtaUpdateStatus otaUpdateStatus() {
  OtaUpdateStatus status = {};
  portENTER_CRITICAL(&s_ota_status_mux);
  status = s_ota_status;
  portEXIT_CRITICAL(&s_ota_status_mux);
  return status;
}

bool skipOtaUpdate(const char* version, char* error,
                   size_t error_capacity) {
  if (version == nullptr || version[0] == '\0') {
    if (error != nullptr && error_capacity > 0) {
      strlcpy(error, "missing release version", error_capacity);
    }
    return false;
  }
  const OtaUpdateStatus status = otaUpdateStatus();
  if (!status.checked || !status.update_available ||
      normalizeVersionTag(String(version)) !=
          normalizeVersionTag(String(status.latest_version))) {
    if (error != nullptr && error_capacity > 0) {
      strlcpy(error, "release is no longer the latest available update",
              error_capacity);
    }
    return false;
  }

  services::PersistentStorageLock lock;
  Preferences prefs;
  if (!prefs.begin(kOtaPrefsNamespace, false)) {
    if (error != nullptr && error_capacity > 0) {
      strlcpy(error, "failed to open OTA preferences", error_capacity);
    }
    return false;
  }
  const size_t written = prefs.putString(kOtaSkippedVersionKey, version);
  prefs.end();
  if (written == 0) {
    if (error != nullptr && error_capacity > 0) {
      strlcpy(error, "failed to save skipped release", error_capacity);
    }
    return false;
  }

  portENTER_CRITICAL(&s_ota_status_mux);
  s_ota_status.skipped = true;
  portEXIT_CRITICAL(&s_ota_status_mux);
  if (error != nullptr && error_capacity > 0) {
    error[0] = '\0';
  }
  return true;
}

bool installLatestRelease(bool verify_sha256, size_t* app_bytes,
                          size_t* filesystem_bytes, char* error,
                          size_t error_capacity) {
  portENTER_CRITICAL(&s_ota_status_mux);
  const bool already_running = s_ota_install_in_progress;
  if (!already_running) {
    s_ota_install_in_progress = true;
  }
  portEXIT_CRITICAL(&s_ota_status_mux);
  if (already_running) {
    if (error != nullptr && error_capacity > 0) {
      strlcpy(error, "an OTA install is already in progress", error_capacity);
    }
    return false;
  }

  struct InstallBusyReset {
    ~InstallBusyReset() {
      portENTER_CRITICAL(&s_ota_status_mux);
      s_ota_install_in_progress = false;
      portEXIT_CRITICAL(&s_ota_status_mux);
    }
  } busy_reset;

  if (app_bytes != nullptr) {
    *app_bytes = 0;
  }
  if (filesystem_bytes != nullptr) {
    *filesystem_bytes = 0;
  }

  OtaReleaseInfo info;
  String install_error;
  if (!fetchLatestOtaReleaseInfo(&info, &install_error)) {
    if (error != nullptr && error_capacity > 0) {
      strlcpy(error, install_error.c_str(), error_capacity);
    }
    return false;
  }
  if (!info.update_available) {
    install_error = "device firmware is already up to date";
  } else if (!info.install_supported || !info.filesystem_supported) {
    install_error =
        "latest release must include both firmware and LittleFS images";
  }
  if (install_error.length() > 0) {
    if (error != nullptr && error_capacity > 0) {
      strlcpy(error, install_error.c_str(), error_capacity);
    }
    return false;
  }

  size_t written_app = 0;
  String computed_sha;
  const String expected_app_sha =
      verify_sha256 ? info.selected_sha256 : "";
  if (!installBinaryFromUrl(info.selected_bin_url, U_FLASH,
                            expected_app_sha, verify_sha256, &written_app,
                            &computed_sha, &install_error)) {
    if (error != nullptr && error_capacity > 0) {
      strlcpy(error, install_error.c_str(), error_capacity);
    }
    return false;
  }

  size_t written_filesystem = 0;
  computed_sha = "";
  const String expected_filesystem_sha =
      verify_sha256 ? info.filesystem_sha256 : "";
  if (!installBinaryFromUrl(info.filesystem_bin_url, U_SPIFFS,
                            expected_filesystem_sha, verify_sha256,
                            &written_filesystem, &computed_sha,
                            &install_error)) {
    const esp_partition_t* running_partition =
        esp_ota_get_running_partition();
    const esp_err_t rollback_result =
        running_partition != nullptr
            ? esp_ota_set_boot_partition(running_partition)
            : ESP_FAIL;
    if (rollback_result != ESP_OK) {
      install_error += "; failed to restore current firmware boot selection";
    } else {
      install_error =
          "firmware staged, but LittleFS install failed; current firmware "
          "boot selection restored: " +
          install_error;
    }
    if (error != nullptr && error_capacity > 0) {
      strlcpy(error, install_error.c_str(), error_capacity);
    }
    return false;
  }

  if (app_bytes != nullptr) {
    *app_bytes = written_app;
  }
  if (filesystem_bytes != nullptr) {
    *filesystem_bytes = written_filesystem;
  }
  if (error != nullptr && error_capacity > 0) {
    error[0] = '\0';
  }
  return true;
}

bool begin() {
  if (s_mounted) {
    return true;
  }
  services::PersistentStorageLock lock;
  if (!LittleFS.begin(false)) {
    PR_SERIAL.println("LittleFS mount failed - web assets unavailable");
    return false;
  }
  s_mounted = true;
  initCpuLoadMonitor();
  PR_SERIAL.println("LittleFS mounted - web assets ready");
  return true;
}

void startStaServer() {
  if (s_active) {
    return;
  }
  if (!s_routes_registered) {
    registerRoutes();
    s_routes_registered = true;
  }
  s_server.begin();
  s_active = true;
}

void stopStaServer() {
  if (!s_active) {
    return;
  }
  s_server.stop();
  s_active = false;
}

void handleClient() {
  if (s_active) {
    s_server.handleClient();
  }
}

bool serverActive() { return s_active; }

}  // namespace services::web
