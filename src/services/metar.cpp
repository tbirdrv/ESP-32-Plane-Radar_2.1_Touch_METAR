#include "services/metar.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <esp_heap_caps.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <new>

#include "config.h"
#include "services/persistent_storage.h"

namespace services::metar {

namespace {

constexpr char kPrefsNamespace[] = "metar";
constexpr char kPrefsBaseKey[] = "base";
constexpr char kPrefsAirportsKey[] = "airports";
constexpr char kPrefsMetarDwellKey[] = "metarSec";
constexpr char kPrefsRadarDwellKey[] = "radarSec";
constexpr uint8_t kDefaultMetarDwellSeconds = 10;
constexpr uint16_t kDefaultRadarDwellSeconds = 60;
constexpr uint8_t kMinMetarDwellSeconds = 3;
constexpr uint8_t kMaxMetarDwellSeconds = 30;
constexpr uint16_t kMinRadarDwellSeconds = 5;
constexpr uint16_t kMaxRadarDwellSeconds = 300;
constexpr unsigned long kRefreshIntervalMs = 5UL * 60UL * 1000UL;
constexpr unsigned long kRetryIntervalMs = kRefreshIntervalMs;
constexpr unsigned long kAirportWeatherRefreshMs = 60UL * 60UL * 1000UL;
constexpr uint32_t kMinHeapForTlsBytes = 45000;
constexpr uint32_t kMinLargestBlockForTlsBytes = 20000;
constexpr uint32_t kMetarTaskStackBytes = 20 * 1024;
constexpr uint32_t kMinMetarTaskStackHeadroomBytes = 3072;
constexpr uint32_t kHistoryRetentionMs = 15UL * 60UL * 1000UL;
constexpr size_t kHistoryCapacity = kMaxSelectedAirports * 4;
constexpr uint16_t kConnectTimeoutMs = 3000;
constexpr uint16_t kRequestTimeoutMs = 12000;
constexpr uint16_t kTlsHandshakeTimeoutSec = 5;
constexpr double kEarthRadiusKm = 6371.0;
constexpr double kTafFallbackRadiusKm = 25.0 * 1.609344;
constexpr size_t kTafBoxResultLimit = 400;

struct Configuration {
  char base[5] = "";
  char airports[kMaxSelectedAirports][5] = {};
  size_t count = 0;
  uint8_t metar_dwell_seconds = kDefaultMetarDwellSeconds;
  uint16_t radar_dwell_seconds = kDefaultRadarDwellSeconds;
  uint32_t generation = 0;
};

struct StoredHistoryEntry {
  HistoryEntry entry;
  uint32_t received_ms = 0;
};

struct MetarStorage {
  Report reports[kMaxSelectedAirports];
  Report fresh_reports[kMaxSelectedAirports];
  StoredHistoryEntry history[kHistoryCapacity];
};

Configuration s_configuration;
MetarStorage* s_storage = nullptr;
Report* s_reports = nullptr;
Report* s_fresh_reports = nullptr;
StoredHistoryEntry* s_history = nullptr;
size_t s_history_count = 0;
size_t s_history_next = 0;
SemaphoreHandle_t s_mutex = nullptr;
TaskHandle_t s_task = nullptr;
volatile bool s_pending = false;
volatile bool s_refresh_after_pending = false;
portMUX_TYPE s_refresh_mux = portMUX_INITIALIZER_UNLOCKED;
bool s_refresh_finished = false;
bool s_refresh_succeeded = false;
uint8_t s_refresh_completed_reports = 0;
uint8_t s_refresh_total_reports = 0;
bool s_has_attempted_refresh = false;
unsigned long s_last_refresh_ms = 0;
unsigned long s_last_attempt_ms = 0;
SemaphoreHandle_t s_airport_weather_mutex = nullptr;
struct AirportWeatherRequest {
  AirportWeatherKind kind = AirportWeatherKind::kForecast;
  AirportWeatherStatus status = AirportWeatherStatus::kIdle;
  char ident[5] = "";
};
AirportWeatherRequest s_airport_weather;
AirportWeatherResult* s_airport_weather_work = nullptr;
const AirportWeatherResult kEmptyAirportWeather;
Report s_airport_weather_report;
bool s_airport_weather_cancelled = false;
bool s_airport_weather_requested = false;
struct AirportWeatherCacheEntry {
  AirportWeatherResult* result = nullptr;
  double latitude_deg = 0.0;
  double longitude_deg = 0.0;
  bool has_location = false;
  unsigned long last_attempt_ms = 0;
  unsigned long last_used_ms = 0;
  bool attempted = false;
};
AirportWeatherCacheEntry s_airport_weather_cache[kMaxSelectedAirports * 2];
int s_airport_weather_slot = -1;
unsigned long s_airport_weather_previous_attempt_ms = 0;
bool s_airport_weather_previously_attempted = false;

bool validIdent(const char* value) {
  if (value == nullptr || strlen(value) != 4) {
    return false;
  }
  for (size_t i = 0; i < 4; ++i) {
    const char c = value[i];
    if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))) {
      return false;
    }
  }
  return true;
}

void uppercaseIdent(char* value) {
  if (value == nullptr) {
    return;
  }
  for (size_t i = 0; value[i] != '\0'; ++i) {
    value[i] = static_cast<char>(toupper(static_cast<unsigned char>(value[i])));
  }
}

void pruneHistory(uint32_t now_ms) {
  while (s_history_count > 0) {
    const size_t oldest =
        (s_history_next + kHistoryCapacity - s_history_count) %
        kHistoryCapacity;
    if (static_cast<uint32_t>(now_ms - s_history[oldest].received_ms) <
        kHistoryRetentionMs) {
      break;
    }
    --s_history_count;
  }
}

void appendHistory(const Report& report, uint32_t received_ms,
                   uint32_t received_at_unix) {
  pruneHistory(received_ms);
  StoredHistoryEntry& entry = s_history[s_history_next];
  strlcpy(entry.entry.ident, report.ident, sizeof(entry.entry.ident));
  strlcpy(entry.entry.raw, report.raw, sizeof(entry.entry.raw));
  entry.entry.received_at_unix = received_at_unix;
  entry.received_ms = received_ms;
  s_history_next = (s_history_next + 1) % kHistoryCapacity;
  if (s_history_count < kHistoryCapacity) {
    ++s_history_count;
  }
}

void advanceRefreshProgress() {
  portENTER_CRITICAL(&s_refresh_mux);
  if (s_pending && s_refresh_completed_reports < s_refresh_total_reports) {
    ++s_refresh_completed_reports;
  }
  portEXIT_CRITICAL(&s_refresh_mux);
}

double toRadians(double degrees) {
  return degrees * (M_PI / 180.0);
}

double distanceKm(double lat1, double lon1, double lat2, double lon2) {
  const double dlat = toRadians(lat2 - lat1);
  const double dlon = toRadians(lon2 - lon1);
  const double a = sin(dlat / 2.0) * sin(dlat / 2.0) +
                   cos(toRadians(lat1)) * cos(toRadians(lat2)) *
                       sin(dlon / 2.0) * sin(dlon / 2.0);
  return kEarthRadiusKm * 2.0 * atan2(sqrt(a), sqrt(1.0 - a));
}

bool requestJson(const String& url, JsonDocument& doc,
                 const JsonDocument* filter = nullptr,
                 int* response_status = nullptr,
                 bool (*cancelled)() = nullptr) {
  if (WiFi.status() != WL_CONNECTED) {
    return false;
  }
  services::PersistentStorageLock lock;
  if (cancelled != nullptr && cancelled()) {
    return false;
  }
  const uint32_t free_heap = ESP.getFreeHeap();
  if (free_heap < kMinHeapForTlsBytes) {
    PR_SERIAL.printf("metar: skipping TLS, low heap (%u bytes)\n", free_heap);
    return false;
  }
  const uint32_t largest_block =
      heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
  if (largest_block < kMinLargestBlockForTlsBytes) {
    PR_SERIAL.printf(
        "metar: skipping TLS, fragmented heap (largest=%u free=%u)\n",
        largest_block, free_heap);
    return false;
  }

  if (cancelled != nullptr) {
    PR_SERIAL.printf("metar: airport weather TLS start internal=%u largest=%u\n",
                     heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                     heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  }
  WiFiClientSecure client;
  client.setInsecure();
  client.setTimeout(kRequestTimeoutMs);
  client.setHandshakeTimeout(kTlsHandshakeTimeoutSec);

  HTTPClient http;
  if (!http.begin(client, url)) {
    return false;
  }
  http.addHeader("Accept", "application/json");
  http.addHeader("Accept-Encoding", "identity");
  http.setConnectTimeout(kConnectTimeoutMs);
  http.setTimeout(kRequestTimeoutMs);
  http.setReuse(false);

  const int status = http.GET();
  if (cancelled != nullptr) {
    PR_SERIAL.printf("metar: airport weather HTTP=%d internal=%u largest=%u min=%u\n",
                     status,
                     heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                     heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                     heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  }
  if (response_status != nullptr) {
    *response_status = status;
  }
  if (status != HTTP_CODE_OK) {
    PR_SERIAL.printf("metar: HTTP %d for %s\n", status, url.c_str());
    http.end();
    return false;
  }

  const DeserializationError error = filter != nullptr
      ? deserializeJson(doc, *http.getStreamPtr(),
                        DeserializationOption::Filter(*filter))
      : deserializeJson(doc, *http.getStreamPtr());
  if (cancelled != nullptr) {
    PR_SERIAL.printf("metar: airport weather JSON internal=%u largest=%u stack=%u\n",
                     heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                     heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                     static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
  }
  http.end();
  if (error) {
    PR_SERIAL.printf("metar: JSON parse failed: %s\n", error.c_str());
    if (cancelled != nullptr && s_airport_weather_work->error[0] == '\0') {
      snprintf(s_airport_weather_work->error,
               sizeof(s_airport_weather_work->error),
               "TAF JSON: %s", error.c_str());
    }
    return false;
  }
  return true;
}

void decodeWeather(char* weather, size_t length);
bool airportWeatherCancelled();
bool airportWeatherRequestBlocked();

void fetchTaf(AirportWeatherResult& result, const char* station) {
  JsonDocument filter;
  filter[0]["icaoId"] = true;
  filter[0]["validTimeFrom"] = true;
  filter[0]["validTimeTo"] = true;
  filter[0]["fcsts"] = true;
  JsonDocument doc;
  int status = 0;
  const String url = String("https://aviationweather.gov/api/data/taf?ids=") +
                     station + "&format=json";
  if (!requestJson(url, doc, &filter, &status, airportWeatherRequestBlocked)) {
    result.status = status == HTTP_CODE_NO_CONTENT
                        ? AirportWeatherStatus::kUnavailable
                        : AirportWeatherStatus::kError;
    if (result.status == AirportWeatherStatus::kError && result.error[0] == '\0') {
      snprintf(result.error, sizeof(result.error), "TAF request failed (%d)", status);
    }
    return;
  }
  JsonArrayConst reports = doc.as<JsonArrayConst>();
  if (reports.isNull()) {
    result.status = AirportWeatherStatus::kError;
    return;
  }
  if (reports.size() == 0) {
    result.status = AirportWeatherStatus::kUnavailable;
    return;
  }
  JsonObjectConst taf = reports[0];
  const char* ident = taf["icaoId"] | "";
  result.valid_from = taf["validTimeFrom"] | 0UL;
  result.valid_to = taf["validTimeTo"] | 0UL;
  const time_t now = time(nullptr);
  if (strcmp(ident, station) != 0 || result.valid_from == 0 ||
      result.valid_to <= result.valid_from) {
    result.status = AirportWeatherStatus::kError;
    return;
  }
  if (now >= 1577836800 && static_cast<uint64_t>(now) >= result.valid_to) {
    result.status = AirportWeatherStatus::kUnavailable;
    return;
  }
  JsonArrayConst periods = taf["fcsts"].as<JsonArrayConst>();
  if (periods.isNull() || periods.size() == 0) {
    result.status = AirportWeatherStatus::kError;
    return;
  }
  for (JsonObjectConst item : periods) {
    if (result.period_count >= kMaxTafPeriods) {
      result.truncated = true;
      break;
    }
    TafPeriod& period = result.periods[result.period_count++];
    period.from = item["timeFrom"] | 0UL;
    period.to = item["timeTo"] | 0UL;
    if (period.from == 0 || period.to <= period.from) {
      result.status = AirportWeatherStatus::kError;
      return;
    }
    const char* change = item["fcstChange"] | "BASE";
    const int probability = item["probability"] | 0;
    if (probability > 0) {
      snprintf(period.change, sizeof(period.change), "%s %d%%", change,
               probability);
    } else {
      strlcpy(period.change, change, sizeof(period.change));
    }
    if (!item["wspd"].isNull()) {
      const String direction = item["wdir"].isNull()
                                   ? String("---")
                                   : item["wdir"].as<String>();
      const int speed = item["wspd"].as<int>();
      if (speed == 0 && item["wgst"].isNull()) {
        strlcpy(period.wind, "Calm", sizeof(period.wind));
      } else if (!item["wgst"].isNull()) {
        snprintf(period.wind, sizeof(period.wind), "%s / %d gust %d kt",
                 direction.c_str(), speed, item["wgst"].as<int>());
      } else {
        snprintf(period.wind, sizeof(period.wind), "%s / %d kt",
                 direction.c_str(), speed);
      }
    } else {
      strlcpy(period.wind, "Not specified", sizeof(period.wind));
    }
    if (!item["visib"].isNull()) {
      const String visibility = item["visib"].as<String>();
      snprintf(period.visibility, sizeof(period.visibility), "%s mi",
               visibility.c_str());
    } else {
      strlcpy(period.visibility, "Not specified", sizeof(period.visibility));
    }
    strlcpy(period.weather, item["wxString"] | "Not specified",
            sizeof(period.weather));
    if (!item["wxString"].isNull()) {
      decodeWeather(period.weather, sizeof(period.weather));
    }
    for (JsonObjectConst cloud : item["clouds"].as<JsonArrayConst>()) {
      char layer[40];
      const char* cover = cloud["cover"] | "?";
      if (strcmp(cover, "FEW") == 0) cover = "Few";
      else if (strcmp(cover, "SCT") == 0) cover = "Scattered";
      else if (strcmp(cover, "BKN") == 0) cover = "Broken";
      else if (strcmp(cover, "OVC") == 0) cover = "Overcast";
      else if (strcmp(cover, "SKC") == 0 || strcmp(cover, "CLR") == 0) cover = "Clear";
      const char* cloud_type = cloud["type"] | "";
      if (cloud["base"].isNull()) {
        snprintf(layer, sizeof(layer), "%s %s", cover, cloud_type);
      } else {
        snprintf(layer, sizeof(layer), "%s %ld ft AGL %s", cover,
                 static_cast<long>(cloud["base"].as<long>()), cloud_type);
      }
      if (period.clouds[0] != '\0') {
        strlcat(period.clouds, ", ", sizeof(period.clouds));
      }
      strlcat(period.clouds, layer, sizeof(period.clouds));
    }
    if (period.clouds[0] == '\0') {
      strlcpy(period.clouds, "Not specified", sizeof(period.clouds));
    }
    if (!item["wshearHgt"].isNull()) {
      snprintf(period.other, sizeof(period.other),
               "Wind shear %ld ft %s/%d kt",
               static_cast<long>(item["wshearHgt"].as<long>()),
               item["wshearDir"].as<String>().c_str(),
               item["wshearSpd"] | 0);
    }
    if (!item["notDecoded"].isNull() ||
        item["icgTurb"].as<JsonArrayConst>().size() > 0 ||
        item["temp"].as<JsonArrayConst>().size() > 0 ||
        !item["vertVis"].isNull() || !item["timeBec"].isNull()) {
      strlcat(period.other, period.other[0] ? "; see full TAF" : "See full TAF",
              sizeof(period.other));
    }
  }
  result.status = AirportWeatherStatus::kReady;
  strlcpy(result.taf_station, station, sizeof(result.taf_station));
}

bool airportWeatherCancelled() {
  xSemaphoreTake(s_airport_weather_mutex, portMAX_DELAY);
  const bool cancelled = s_airport_weather_cancelled;
  xSemaphoreGive(s_airport_weather_mutex);
  return cancelled;
}

bool airportWeatherRequestBlocked() {
  if (airportWeatherCancelled()) {
    return true;
  }
  const uint32_t internal_free =
      heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  const uint32_t internal_largest =
      heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (internal_free >= 64000 && internal_largest >= 45000) {
    return false;
  }
  snprintf(s_airport_weather_work->error, sizeof(s_airport_weather_work->error),
           "Memory %u / %u bytes", internal_free, internal_largest);
  PR_SERIAL.printf("metar: airport weather low internal heap (%u, largest %u)\n",
                   internal_free, internal_largest);
  return true;
}

struct NearbyTaf {
  char ident[5];
  double distance_km;
};

bool findNearbyTafsInBox(double min_lat, double min_lon, double max_lat,
                         double max_lon, NearbyTaf* candidates, size_t& count) {
  char bbox[96];
  snprintf(bbox, sizeof(bbox), "%.4f,%.4f,%.4f,%.4f",
           floor(min_lat * 10000.0) / 10000.0,
           floor(min_lon * 10000.0) / 10000.0,
           ceil(max_lat * 10000.0) / 10000.0,
           ceil(max_lon * 10000.0) / 10000.0);
  const String url = String("https://aviationweather.gov/api/data/taf?bbox=") +
                     bbox + "&format=json";
  JsonDocument filter;
  filter[0]["icaoId"] = true;
  filter[0]["lat"] = true;
  filter[0]["lon"] = true;
  JsonDocument doc;
  int status = 0;
  if (!requestJson(url, doc, &filter, &status, airportWeatherRequestBlocked)) {
    if (status == HTTP_CODE_NO_CONTENT) {
      return true;
    }
    if (s_airport_weather_work->error[0] == '\0') {
      snprintf(s_airport_weather_work->error,
               sizeof(s_airport_weather_work->error),
               "Nearby TAF search failed (%d)", status);
    }
    return false;
  }
  const JsonArrayConst reports = doc.as<JsonArrayConst>();
  if (reports.isNull() || reports.size() >= kTafBoxResultLimit) {
    strlcpy(s_airport_weather_work->error, "Nearby TAF search incomplete",
            sizeof(s_airport_weather_work->error));
    return false;
  }
  for (JsonObjectConst report : reports) {
    const char* ident = report["icaoId"] | "";
    if (!validIdent(ident) ||
        strcmp(ident, s_airport_weather_report.ident) == 0 ||
        !report["lat"].is<double>() || !report["lon"].is<double>()) {
      continue;
    }
    const double lat = report["lat"].as<double>();
    const double lon = report["lon"].as<double>();
    if (!std::isfinite(lat) || !std::isfinite(lon) ||
        lat < -90.0 || lat > 90.0 || lon < -180.0 || lon > 180.0) {
      continue;
    }
    const double distance = distanceKm(s_airport_weather_report.latitude_deg,
                                       s_airport_weather_report.longitude_deg,
                                       lat, lon);
    if (distance > kTafFallbackRadiusKm) {
      continue;
    }
    bool duplicate = false;
    for (size_t i = 0; i < count; ++i) {
      if (strcmp(candidates[i].ident, ident) == 0) {
        duplicate = true;
        break;
      }
    }
    if (!duplicate) {
      strlcpy(candidates[count].ident, ident, sizeof(candidates[count].ident));
      candidates[count++].distance_km = distance;
    }
  }
  return true;
}

void fetchNearbyTaf(AirportWeatherResult& result) {
  const double lat = s_airport_weather_report.latitude_deg;
  const double lon = s_airport_weather_report.longitude_deg;
  if (!std::isfinite(lat) || !std::isfinite(lon) || lat < -90.0 ||
      lat > 90.0 || lon < -180.0 || lon > 180.0) {
    result.status = AirportWeatherStatus::kError;
    strlcpy(result.error, "Airport location invalid", sizeof(result.error));
    return;
  }
  void* memory = heap_caps_malloc(2 * kTafBoxResultLimit * sizeof(NearbyTaf),
                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (memory == nullptr) {
    result.status = AirportWeatherStatus::kError;
    strlcpy(result.error, "Nearby TAF memory unavailable", sizeof(result.error));
    return;
  }
  std::unique_ptr<NearbyTaf, decltype(&free)> candidates(
      new (memory) NearbyTaf[2 * kTafBoxResultLimit], &free);
  const double angular_radius = kTafFallbackRadiusKm / kEarthRadiusKm;
  const double lat_delta = angular_radius * 180.0 / M_PI;
  const double min_lat = std::max(-90.0, lat - lat_delta);
  const double max_lat = std::min(90.0, lat + lat_delta);
  const double lon_delta =
      min_lat <= -90.0 || max_lat >= 90.0
          ? 180.0
          : asin(std::min(1.0, sin(angular_radius) / cos(toRadians(lat)))) *
                180.0 / M_PI;
  const double west = lon - lon_delta;
  const double east = lon + lon_delta;
  size_t count = 0;
  bool found = false;
  if (lon_delta >= 180.0) {
    found = findNearbyTafsInBox(min_lat, -180.0, max_lat, 180.0,
                                candidates.get(), count);
  } else if (west < -180.0) {
    found = findNearbyTafsInBox(min_lat, west + 360.0, max_lat, 180.0,
                                candidates.get(), count) &&
            findNearbyTafsInBox(min_lat, -180.0, max_lat, east,
                                candidates.get(), count);
  } else if (east > 180.0) {
    found = findNearbyTafsInBox(min_lat, west, max_lat, 180.0,
                                candidates.get(), count) &&
            findNearbyTafsInBox(min_lat, -180.0, max_lat, east - 360.0,
                                candidates.get(), count);
  } else {
    found = findNearbyTafsInBox(min_lat, west, max_lat, east,
                                candidates.get(), count);
  }
  if (!found) {
    result.status = AirportWeatherStatus::kError;
    return;
  }
  std::sort(candidates.get(), candidates.get() + count,
            [](const NearbyTaf& a, const NearbyTaf& b) {
              return a.distance_km < b.distance_km ||
                     (a.distance_km == b.distance_km &&
                      strcmp(a.ident, b.ident) < 0);
            });
  for (size_t i = 0; i < count && !airportWeatherCancelled(); ++i) {
    fetchTaf(result, candidates.get()[i].ident);
    if (result.status == AirportWeatherStatus::kReady) {
      result.taf_distance_miles =
          static_cast<float>(candidates.get()[i].distance_km / 1.609344);
      return;
    }
    if (result.status != AirportWeatherStatus::kUnavailable) {
      return;
    }
  }
}

void processAirportWeather() {
  AirportWeatherResult& work = *s_airport_weather_work;
  work = kEmptyAirportWeather;
  work.kind = s_airport_weather.kind;
  strlcpy(work.ident, s_airport_weather_report.ident, sizeof(work.ident));
  if (airportWeatherCancelled()) {
    work.status = AirportWeatherStatus::kError;
    strlcpy(work.error, "Request cancelled", sizeof(work.error));
  } else if (work.kind == AirportWeatherKind::kForecast) {
    const bool ok = s_airport_weather_report.has_location &&
        services::weather::fetchForecastForLocation(
            s_airport_weather_report.latitude_deg,
            s_airport_weather_report.longitude_deg,
            &work.forecast, airportWeatherRequestBlocked);
    work.status =
        ok ? AirportWeatherStatus::kReady : AirportWeatherStatus::kError;
    if (!ok && work.error[0] == '\0') {
      strlcpy(work.error,
              s_airport_weather_report.has_location
                  ? "Forecast request failed" : "Airport location unavailable",
              sizeof(work.error));
    }
  } else {
    fetchTaf(work, s_airport_weather_report.ident);
    if (work.status == AirportWeatherStatus::kUnavailable &&
        !s_airport_weather_report.has_location) {
      work.status = AirportWeatherStatus::kError;
      strlcpy(work.error, "Airport location unavailable", sizeof(work.error));
    }
    if (work.status == AirportWeatherStatus::kUnavailable &&
        s_airport_weather_report.has_location && !airportWeatherCancelled()) {
      fetchNearbyTaf(work);
    }
  }
  xSemaphoreTake(s_airport_weather_mutex, portMAX_DELAY);
  AirportWeatherCacheEntry& entry = s_airport_weather_cache[s_airport_weather_slot];
  if (s_airport_weather_cancelled) {
    entry.last_attempt_ms = s_airport_weather_previous_attempt_ms;
    entry.attempted = s_airport_weather_previously_attempted;
  } else {
    *entry.result = work;
  }
  s_airport_weather.status = work.status;
  xSemaphoreGive(s_airport_weather_mutex);
}

bool loadBaseCoordinates(const char* base, double* lat, double* lon) {
  JsonDocument filter;
  filter[0]["lat"] = true;
  filter[0]["lon"] = true;
  JsonDocument doc;
  const String url = String("https://aviationweather.gov/api/data/stationinfo?ids=") +
                     base + "&format=json";
  if (!requestJson(url, doc, &filter) || !doc.is<JsonArray>() || doc.size() == 0) {
    return false;
  }
  const JsonObjectConst station = doc[0].as<JsonObjectConst>();
  if (!station["lat"].is<double>() || !station["lon"].is<double>()) {
    return false;
  }
  *lat = station["lat"].as<double>();
  *lon = station["lon"].as<double>();
  return true;
}

bool isMetarStation(JsonArrayConst types) {
  for (JsonVariantConst type : types) {
    if (type.as<const char*>() != nullptr &&
        strcmp(type.as<const char*>(), "METAR") == 0) {
      return true;
    }
  }
  return false;
}

void insertNearby(NearbyAirport* airports, size_t capacity, size_t* count,
                  const NearbyAirport& candidate) {
  for (size_t i = 0; i < *count; ++i) {
    if (strcmp(airports[i].ident, candidate.ident) == 0) {
      return;
    }
  }
  size_t position = 0;
  while (position < *count &&
         airports[position].distance_km <= candidate.distance_km) {
    ++position;
  }
  if (position >= capacity) {
    return;
  }
  const size_t new_count = std::min(capacity, *count + 1);
  for (size_t i = new_count; i > position + 1; --i) {
    airports[i - 1] = airports[i - 2];
  }
  airports[position] = candidate;
  *count = new_count;
}

bool findNearbyInBox(double base_lat, double base_lon, double radius_degrees,
                     NearbyAirport* airports, size_t capacity, size_t* count) {
  const double cos_lat = std::max(0.15, fabs(cos(toRadians(base_lat))));
  const double lat_delta = radius_degrees;
  const double lon_delta = std::min(180.0, radius_degrees / cos_lat);
  const double min_lat = std::max(-90.0, base_lat - lat_delta);
  const double max_lat = std::min(90.0, base_lat + lat_delta);
  const double min_lon = std::max(-180.0, base_lon - lon_delta);
  const double max_lon = std::min(180.0, base_lon + lon_delta);

  char bbox[96];
  snprintf(bbox, sizeof(bbox), "%.3f,%.3f,%.3f,%.3f",
           min_lat, min_lon, max_lat, max_lon);
  JsonDocument filter;
  filter[0]["icaoId"] = true;
  filter[0]["site"] = true;
  filter[0]["lat"] = true;
  filter[0]["lon"] = true;
  filter[0]["siteType"] = true;
  JsonDocument doc;
  const String url = String("https://aviationweather.gov/api/data/stationinfo?bbox=") +
                     bbox + "&format=json";
  if (!requestJson(url, doc, &filter) || !doc.is<JsonArray>()) {
    return false;
  }

  for (JsonObjectConst station : doc.as<JsonArrayConst>()) {
    const char* ident = station["icaoId"] | "";
    if (!validIdent(ident) ||
        !isMetarStation(station["siteType"].as<JsonArrayConst>()) ||
        !station["lat"].is<double>() || !station["lon"].is<double>()) {
      continue;
    }
    NearbyAirport candidate;
    strlcpy(candidate.ident, ident, sizeof(candidate.ident));
    uppercaseIdent(candidate.ident);
    strlcpy(candidate.name, station["site"] | "", sizeof(candidate.name));
    candidate.lat = station["lat"].as<double>();
    candidate.lon = station["lon"].as<double>();
    candidate.distance_km = static_cast<float>(
        distanceKm(base_lat, base_lon, candidate.lat, candidate.lon));
    insertNearby(airports, capacity, count, candidate);
  }
  return true;
}

bool fillNearby(const char* base, NearbyAirport* airports, size_t capacity,
                size_t* count) {
  char normalized[5];
  strlcpy(normalized, base, sizeof(normalized));
  uppercaseIdent(normalized);
  if (!validIdent(normalized) || airports == nullptr || capacity == 0 ||
      count == nullptr) {
    return false;
  }
  *count = 0;
  double base_lat = 0.0;
  double base_lon = 0.0;
  if (!loadBaseCoordinates(normalized, &base_lat, &base_lon)) {
    return false;
  }
  for (const double radius : {2.0, 5.0, 10.0}) {
    if (!findNearbyInBox(base_lat, base_lon, radius, airports, capacity, count)) {
      return false;
    }
    if (*count >= capacity &&
        airports[capacity - 1].distance_km <= static_cast<float>(radius * 110.0)) {
      break;
    }
  }
  return *count > 0;
}

bool parseNumber(JsonVariantConst value, float* out) {
  if (value.is<float>() || value.is<int>() || value.is<unsigned int>()) {
    *out = value.as<float>();
    return std::isfinite(*out);
  }
  if (value.is<const char*>()) {
    const char* text = value.as<const char*>();
    if (text == nullptr || text[0] == '\0') {
      return false;
    }
    char* end = nullptr;
    const float parsed = strtof(text, &end);
    if (end == text || (end != nullptr && *end != '\0') || !std::isfinite(parsed)) {
      return false;
    }
    *out = parsed;
    return true;
  }
  return false;
}

void copyString(char* destination, size_t length, JsonVariantConst value) {
  const char* text = value.as<const char*>();
  if (text != nullptr) {
    strlcpy(destination, text, length);
  } else if (value.is<int>()) {
    snprintf(destination, length, "%d", value.as<int>());
  } else if (value.is<float>()) {
    snprintf(destination, length, "%.0f", static_cast<double>(value.as<float>()));
  } else {
    destination[0] = '\0';
  }
}

const char* weatherPhenomenon(const char* code) {
  if (strcmp(code, "DZ") == 0) return "drizzle";
  if (strcmp(code, "RA") == 0) return "rain";
  if (strcmp(code, "SN") == 0) return "snow";
  if (strcmp(code, "SG") == 0) return "snow grains";
  if (strcmp(code, "IC") == 0) return "ice crystals";
  if (strcmp(code, "PL") == 0) return "ice pellets";
  if (strcmp(code, "GR") == 0) return "hail";
  if (strcmp(code, "GS") == 0) return "small hail";
  if (strcmp(code, "BR") == 0) return "mist";
  if (strcmp(code, "FG") == 0) return "fog";
  if (strcmp(code, "FU") == 0) return "smoke";
  if (strcmp(code, "VA") == 0) return "volcanic ash";
  if (strcmp(code, "DU") == 0) return "dust";
  if (strcmp(code, "SA") == 0) return "sand";
  if (strcmp(code, "HZ") == 0) return "haze";
  if (strcmp(code, "PY") == 0) return "spray";
  if (strcmp(code, "PO") == 0) return "dust whirls";
  if (strcmp(code, "SQ") == 0) return "squalls";
  if (strcmp(code, "FC") == 0) return "funnel cloud";
  if (strcmp(code, "SS") == 0) return "sandstorm";
  if (strcmp(code, "DS") == 0) return "dust storm";
  if (strcmp(code, "UP") == 0) return "unknown precipitation";
  return nullptr;
}

void decodeWeather(char* weather, size_t length) {
  if (weather == nullptr || weather[0] == '\0') {
    return;
  }
  bool already_readable = false;
  for (const char* c = weather; *c != '\0'; ++c) {
    if (*c >= 'a' && *c <= 'z') {
      already_readable = true;
      break;
    }
  }
  if (already_readable) {
    return;
  }

  char codes[sizeof(Report::weather)];
  strlcpy(codes, weather, sizeof(codes));
  char decoded[sizeof(Report::weather)] = "";
  bool all_decoded = true;
  char* save_ptr = nullptr;
  char* token = strtok_r(codes, " ", &save_ptr);
  while (token != nullptr) {
    char* code = token;
    const bool vicinity = strncmp(code, "VC", 2) == 0;
    if (vicinity) code += 2;
    const char* intensity = "";
    if (*code == '-') {
      intensity = "Light ";
      ++code;
    } else if (*code == '+') {
      intensity = "Heavy ";
      ++code;
    }

    const char* descriptor = "";
    if (strncmp(code, "TS", 2) == 0) {
      descriptor = "thunderstorms";
      code += 2;
    } else if (strncmp(code, "SH", 2) == 0) {
      descriptor = "showers";
      code += 2;
    } else if (strncmp(code, "FZ", 2) == 0) {
      descriptor = "freezing";
      code += 2;
    } else if (strncmp(code, "BL", 2) == 0) {
      descriptor = "blowing";
      code += 2;
    } else if (strncmp(code, "DR", 2) == 0) {
      descriptor = "drifting";
      code += 2;
    } else if (strncmp(code, "MI", 2) == 0) {
      descriptor = "shallow";
      code += 2;
    } else if (strncmp(code, "PR", 2) == 0) {
      descriptor = "partial";
      code += 2;
    } else if (strncmp(code, "BC", 2) == 0) {
      descriptor = "patchy";
      code += 2;
    }

    char phenomena[32] = "";
    size_t phenomena_used = 0;
    bool recognized = descriptor[0] != '\0';
    while (code[0] != '\0' && code[1] != '\0') {
      char phenomenon_code[3] = {code[0], code[1], '\0'};
      const char* phenomenon = weatherPhenomenon(phenomenon_code);
      if (phenomenon == nullptr) {
        recognized = false;
        break;
      }
      const int written = snprintf(
          phenomena + phenomena_used, sizeof(phenomena) - phenomena_used,
          "%s%s", phenomena_used == 0 ? "" : " and ", phenomenon);
      if (written > 0) {
        phenomena_used = std::min(sizeof(phenomena) - 1,
                                  phenomena_used + static_cast<size_t>(written));
      }
      recognized = true;
      code += 2;
    }
    if (*code != '\0') {
      recognized = false;
    }

    char phrase[sizeof(Report::weather)] = "";
    if (recognized) {
      if (descriptor[0] != '\0' && phenomena[0] != '\0') {
        if (strcmp(descriptor, "showers") == 0) {
          snprintf(phrase, sizeof(phrase), "%s %s", phenomena, descriptor);
        } else if (strcmp(descriptor, "freezing") == 0) {
          snprintf(phrase, sizeof(phrase), "%s %s", descriptor, phenomena);
        } else {
          snprintf(phrase, sizeof(phrase), "%s with %s", descriptor,
                   phenomena);
        }
      } else if (descriptor[0] != '\0') {
        strlcpy(phrase, descriptor, sizeof(phrase));
      } else if (phenomena[0] != '\0') {
        strlcpy(phrase, phenomena, sizeof(phrase));
      }
    }
    if (!recognized || phrase[0] == '\0') {
      all_decoded = false;
      strlcpy(phrase, token, sizeof(phrase));
    } else {
      phrase[0] = static_cast<char>(toupper(static_cast<unsigned char>(phrase[0])));
      if (intensity[0] != '\0') {
        char intensified[sizeof(phrase)];
        snprintf(intensified, sizeof(intensified), "%s%s", intensity, phrase);
        strlcpy(phrase, intensified, sizeof(phrase));
      }
      if (vicinity) {
        char vicinity_phrase[sizeof(phrase)];
        snprintf(vicinity_phrase, sizeof(vicinity_phrase), "Vicinity %s", phrase);
        strlcpy(phrase, vicinity_phrase, sizeof(phrase));
      }
    }

    const size_t used = strlen(decoded);
    if (used < sizeof(decoded) - 1) {
      snprintf(decoded + used, sizeof(decoded) - used, "%s%s",
               used == 0 ? "" : ", ", phrase);
    }
    token = strtok_r(nullptr, " ", &save_ptr);
  }
  if (all_decoded && decoded[0] != '\0') {
    strlcpy(weather, decoded, length);
  }
}

void decodeReport(JsonObjectConst object, Report* report) {
  memset(report, 0, sizeof(*report));
  copyString(report->ident, sizeof(report->ident), object["icaoId"]);
  copyString(report->name, sizeof(report->name), object["name"]);
  copyString(report->category, sizeof(report->category), object["fltCat"]);
  copyString(report->raw, sizeof(report->raw), object["rawOb"]);
  copyString(report->wind_direction, sizeof(report->wind_direction), object["wdir"]);
  copyString(report->visibility, sizeof(report->visibility), object["visib"]);
  copyString(report->weather, sizeof(report->weather), object["wxString"]);
  decodeWeather(report->weather, sizeof(report->weather));
  report->has_wind_speed = parseNumber(object["wspd"], &report->wind_speed_kt);
  report->has_wind_gust = parseNumber(object["wgst"], &report->wind_gust_kt);
  report->has_temperature = parseNumber(object["temp"], &report->temperature_c);
  report->has_dewpoint = parseNumber(object["dewp"], &report->dewpoint_c);
  report->has_altimeter = parseNumber(object["altim"], &report->altimeter_hpa);
  report->invalid_wind_data =
      (!object["wspd"].isNull() && !report->has_wind_speed) ||
      (!object["wgst"].isNull() && !report->has_wind_gust);
  report->invalid_visibility_data =
      !object["visib"].isNull() && report->visibility[0] == '\0';
  report->invalid_temperature_data =
      (!object["temp"].isNull() && !report->has_temperature) ||
      (!object["dewp"].isNull() && !report->has_dewpoint);
  report->invalid_altimeter_data =
      !object["altim"].isNull() && !report->has_altimeter;
  float latitude = 0.0f;
  float longitude = 0.0f;
  if (parseNumber(object["lat"], &latitude) &&
      parseNumber(object["lon"], &longitude) && latitude >= -90.0f &&
      latitude <= 90.0f && longitude >= -180.0f && longitude <= 180.0f) {
    report->latitude_deg = latitude;
    report->longitude_deg = longitude;
    report->has_location = true;
  }
  float elevation_m = 0.0f;
  if (parseNumber(object["elev"], &elevation_m)) {
    const long elevation_ft = lroundf(elevation_m * 3.28084f);
    if (elevation_ft >= -1500 && elevation_ft <= 30000) {
      report->elevation_ft = static_cast<int32_t>(elevation_ft);
      report->has_elevation = true;
    }
  }
  report->observed_unix = object["obsTime"] | 0U;

  size_t used = 0;
  for (JsonObjectConst layer : object["clouds"].as<JsonArrayConst>()) {
    const char* cover = layer["cover"] | "";
    const int base_ft = layer["base"] | 0;
    if (cover[0] == '\0' || used >= sizeof(report->clouds) - 1) {
      continue;
    }
    const int written = snprintf(report->clouds + used,
                                 sizeof(report->clouds) - used,
                                 "%s%s%03d", used > 0 ? " " : "", cover,
                                 std::max(0, base_ft / 100) % 1000);
    if (written > 0) {
      used = std::min(sizeof(report->clouds) - 1,
                      used + static_cast<size_t>(written));
    }
  }
  if (used == 0) {
    copyString(report->clouds, sizeof(report->clouds), object["cover"]);
  }
}

bool parseTextNumber(const char* text, float* out) {
  if (text == nullptr || text[0] == '\0' || strcmp(text, "M") == 0) {
    return false;
  }
  char* end = nullptr;
  const float value = strtof(text, &end);
  if (end == text || end == nullptr || *end != '\0' || !std::isfinite(value)) {
    return false;
  }
  *out = value;
  return true;
}

const char* tsvValue(char* const* fields, size_t count, int index) {
  return index >= 0 && static_cast<size_t>(index) < count ? fields[index] : "";
}

size_t splitTsv(char* line, char** fields, size_t capacity) {
  if (line == nullptr || fields == nullptr || capacity == 0) {
    return 0;
  }
  size_t count = 1;
  fields[0] = line;
  for (char* cursor = line; *cursor != '\0'; ++cursor) {
    if (*cursor == '\t') {
      *cursor = '\0';
      if (count == capacity) {
        return 0;
      }
      fields[count++] = cursor + 1;
    }
  }
  return count;
}

int findTsvColumn(char* const* headers, size_t count, const char* name) {
  for (size_t i = 0; i < count; ++i) {
    if (strcmp(headers[i], name) == 0) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

struct IemColumns {
  int station = -1;
  int valid = -1;
  int latitude = -1;
  int longitude = -1;
  int elevation = -1;
  int temperature_f = -1;
  int dewpoint_f = -1;
  int wind_direction = -1;
  int wind_speed = -1;
  int wind_gust = -1;
  int visibility = -1;
  int altimeter = -1;
  int weather = -1;
  int sky_cover[4] = {-1, -1, -1, -1};
  int sky_base[4] = {-1, -1, -1, -1};
  int metar = -1;
};

IemColumns mapIemColumns(char** headers, size_t count) {
  IemColumns columns;
  columns.station = findTsvColumn(headers, count, "station");
  columns.valid = findTsvColumn(headers, count, "valid");
  columns.latitude = findTsvColumn(headers, count, "lat");
  columns.longitude = findTsvColumn(headers, count, "lon");
  columns.elevation = findTsvColumn(headers, count, "elevation");
  columns.temperature_f = findTsvColumn(headers, count, "tmpf");
  columns.dewpoint_f = findTsvColumn(headers, count, "dwpf");
  columns.wind_direction = findTsvColumn(headers, count, "drct");
  columns.wind_speed = findTsvColumn(headers, count, "sknt");
  columns.wind_gust = findTsvColumn(headers, count, "gust");
  columns.visibility = findTsvColumn(headers, count, "vsby");
  columns.altimeter = findTsvColumn(headers, count, "alti");
  columns.weather = findTsvColumn(headers, count, "wxcodes");
  columns.metar = findTsvColumn(headers, count, "metar");
  for (size_t i = 0; i < 4; ++i) {
    char name[8];
    snprintf(name, sizeof(name), "skyc%u", static_cast<unsigned>(i + 1));
    columns.sky_cover[i] = findTsvColumn(headers, count, name);
    snprintf(name, sizeof(name), "skyl%u", static_cast<unsigned>(i + 1));
    columns.sky_base[i] = findTsvColumn(headers, count, name);
  }
  return columns;
}

bool parseUtcTimestamp(const char* value, uint32_t* timestamp) {
  int year = 0;
  int month = 0;
  int day = 0;
  int hour = 0;
  int minute = 0;
  char trailing = '\0';
  if (value == nullptr ||
      sscanf(value, "%d-%d-%d %d:%d%c", &year, &month, &day, &hour,
             &minute, &trailing) != 5 ||
      year < 1970 || year > 2100 || month < 1 || month > 12 || day < 1 ||
      hour < 0 || hour > 23 || minute < 0 || minute > 59) {
    return false;
  }
  const bool leap_year =
      (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
  const int days_in_month[] = {31, leap_year ? 29 : 28, 31, 30, 31, 30,
                               31, 31, 30, 31, 30, 31};
  if (day > days_in_month[month - 1]) {
    return false;
  }

  int adjusted_year = year - (month <= 2 ? 1 : 0);
  const int era =
      (adjusted_year >= 0 ? adjusted_year : adjusted_year - 399) / 400;
  const unsigned year_of_era =
      static_cast<unsigned>(adjusted_year - era * 400);
  const int adjusted_month = month + (month > 2 ? -3 : 9);
  const unsigned day_of_year =
      static_cast<unsigned>((153 * adjusted_month + 2) / 5 + day - 1);
  const unsigned day_of_era =
      year_of_era * 365 + year_of_era / 4 - year_of_era / 100 + day_of_year;
  const int64_t days_since_epoch =
      static_cast<int64_t>(era) * 146097 + day_of_era - 719468;
  const int64_t seconds =
      days_since_epoch * 86400 + hour * 3600 + minute * 60;
  if (seconds <= 0 || seconds > UINT32_MAX) {
    return false;
  }
  *timestamp = static_cast<uint32_t>(seconds);
  return true;
}

bool parseMetarIdentifier(const char* raw, char ident[5]) {
  if (raw == nullptr) {
    return false;
  }
  const char* token = raw;
  while (*token == ' ' || *token == '\t') {
    ++token;
  }
  if (strncmp(token, "METAR ", 6) == 0) {
    token += 6;
  } else if (strncmp(token, "SPECI ", 6) == 0) {
    token += 6;
  }
  size_t length = 0;
  while (token[length] != '\0' && token[length] != ' ' &&
         token[length] != '\t' && length < 5) {
    ++length;
  }
  if (length != 4) {
    return false;
  }
  memcpy(ident, token, 4);
  ident[4] = '\0';
  return validIdent(ident);
}

bool parseMetarTemperatureGroup(const char* raw, float* temperature,
                                float* dewpoint) {
  char text[sizeof(Report::raw)];
  strlcpy(text, raw, sizeof(text));
  char* save_ptr = nullptr;
  for (char* token = strtok_r(text, " ", &save_ptr); token != nullptr;
       token = strtok_r(nullptr, " ", &save_ptr)) {
    if (strlen(token) == 9 && token[0] == 'T' &&
        (token[1] == '0' || token[1] == '1') &&
        isdigit(static_cast<unsigned char>(token[2])) &&
        isdigit(static_cast<unsigned char>(token[3])) &&
        isdigit(static_cast<unsigned char>(token[4])) &&
        (token[5] == '0' || token[5] == '1') &&
        isdigit(static_cast<unsigned char>(token[6])) &&
        isdigit(static_cast<unsigned char>(token[7])) &&
        isdigit(static_cast<unsigned char>(token[8]))) {
      const int temperature_tenths =
          (token[2] - '0') * 100 + (token[3] - '0') * 10 + token[4] - '0';
      const int dewpoint_tenths =
          (token[6] - '0') * 100 + (token[7] - '0') * 10 + token[8] - '0';
      *temperature = (token[1] == '1' ? -1.0f : 1.0f) *
                     static_cast<float>(temperature_tenths) / 10.0f;
      *dewpoint = (token[5] == '1' ? -1.0f : 1.0f) *
                  static_cast<float>(dewpoint_tenths) / 10.0f;
      return true;
    }
    char* slash = strchr(token, '/');
    if (slash != nullptr && slash != token && slash[1] != '\0') {
      *slash = '\0';
      const char* temperature_text = token;
      const char* dewpoint_text = slash + 1;
      const bool temperature_negative = *temperature_text == 'M';
      const bool dewpoint_negative = *dewpoint_text == 'M';
      if (temperature_negative) ++temperature_text;
      if (dewpoint_negative) ++dewpoint_text;
      if (*temperature_text != '\0' && *dewpoint_text != '\0' &&
          strspn(temperature_text, "0123456789") == strlen(temperature_text) &&
          strspn(dewpoint_text, "0123456789") == strlen(dewpoint_text)) {
        *temperature = static_cast<float>(atoi(temperature_text)) *
                       (temperature_negative ? -1.0f : 1.0f);
        *dewpoint = static_cast<float>(atoi(dewpoint_text)) *
                    (dewpoint_negative ? -1.0f : 1.0f);
        return true;
      }
    }
  }
  return false;
}

void formatIemVisibility(float visibility, char* output, size_t output_size) {
  if (visibility >= 10.0f) {
    strlcpy(output, "10+", output_size);
    return;
  }
  snprintf(output, output_size, "%.2f", static_cast<double>(visibility));
  size_t length = strlen(output);
  while (length > 0 && output[length - 1] == '0') {
    output[--length] = '\0';
  }
  if (length > 0 && output[length - 1] == '.') {
    output[--length] = '\0';
  }
}

void decodeIemReport(char* const* fields, size_t count,
                     const IemColumns& columns, const char* ident,
                     uint32_t observed_unix, Report* report) {
  memset(report, 0, sizeof(*report));
  strlcpy(report->ident, ident, sizeof(report->ident));
  strlcpy(report->name, ident, sizeof(report->name));
  strlcpy(report->raw, tsvValue(fields, count, columns.metar),
          sizeof(report->raw));
  report->observed_unix = observed_unix;

  float value = 0.0f;
  if (parseTextNumber(tsvValue(fields, count, columns.temperature_f), &value)) {
    report->temperature_c = (value - 32.0f) * (5.0f / 9.0f);
    report->has_temperature = true;
  }
  if (parseTextNumber(tsvValue(fields, count, columns.dewpoint_f), &value)) {
    report->dewpoint_c = (value - 32.0f) * (5.0f / 9.0f);
    report->has_dewpoint = true;
  }
  if (!report->has_temperature || !report->has_dewpoint) {
    float temperature = 0.0f;
    float dewpoint = 0.0f;
    if (parseMetarTemperatureGroup(report->raw, &temperature, &dewpoint)) {
      if (!report->has_temperature) {
        report->temperature_c = temperature;
        report->has_temperature = true;
      }
      if (!report->has_dewpoint) {
        report->dewpoint_c = dewpoint;
        report->has_dewpoint = true;
      }
    }
  }

  if (parseTextNumber(tsvValue(fields, count, columns.wind_direction), &value)) {
    snprintf(report->wind_direction, sizeof(report->wind_direction), "%.0f",
             static_cast<double>(value));
  }
  report->has_wind_speed =
      parseTextNumber(tsvValue(fields, count, columns.wind_speed),
                      &report->wind_speed_kt);
  report->has_wind_gust =
      parseTextNumber(tsvValue(fields, count, columns.wind_gust),
                      &report->wind_gust_kt);
  report->invalid_wind_data =
      (tsvValue(fields, count, columns.wind_speed)[0] != '\0' &&
       !report->has_wind_speed &&
       strcmp(tsvValue(fields, count, columns.wind_speed), "M") != 0) ||
      (tsvValue(fields, count, columns.wind_gust)[0] != '\0' &&
       !report->has_wind_gust &&
       strcmp(tsvValue(fields, count, columns.wind_gust), "M") != 0);

  if (parseTextNumber(tsvValue(fields, count, columns.visibility), &value)) {
    formatIemVisibility(value, report->visibility, sizeof(report->visibility));
  } else {
    strlcpy(report->visibility,
            tsvValue(fields, count, columns.visibility),
            sizeof(report->visibility));
    report->invalid_visibility_data =
        report->visibility[0] != '\0' &&
        strcmp(report->visibility, "M") != 0;
  }
  if (parseTextNumber(tsvValue(fields, count, columns.altimeter), &value)) {
    report->altimeter_hpa = value * 33.8638867f;
    report->has_altimeter = true;
  } else {
    report->invalid_altimeter_data =
        tsvValue(fields, count, columns.altimeter)[0] != '\0' &&
        strcmp(tsvValue(fields, count, columns.altimeter), "M") != 0;
  }
  const char* weather = tsvValue(fields, count, columns.weather);
  if (weather[0] != '\0' && strcmp(weather, "M") != 0) {
    strlcpy(report->weather, weather, sizeof(report->weather));
    decodeWeather(report->weather, sizeof(report->weather));
  }

  bool clouds_known = false;
  bool ceiling_layer = false;
  bool ceiling_known = true;
  float ceiling_ft = 100000.0f;
  size_t clouds_used = 0;
  for (size_t i = 0; i < 4; ++i) {
    const char* cover = tsvValue(fields, count, columns.sky_cover[i]);
    if (cover[0] == '\0' || strcmp(cover, "M") == 0) {
      continue;
    }
    clouds_known = true;
    if (clouds_used > 0 && clouds_used < sizeof(report->clouds) - 1) {
      report->clouds[clouds_used++] = ' ';
      report->clouds[clouds_used] = '\0';
    }
    const bool ceiling_cover = strcmp(cover, "BKN") == 0 ||
                               strcmp(cover, "OVC") == 0 ||
                               strcmp(cover, "VV") == 0;
    if (ceiling_cover) {
      ceiling_layer = true;
      float base_ft = 0.0f;
      if (parseTextNumber(tsvValue(fields, count, columns.sky_base[i]),
                          &base_ft)) {
        ceiling_ft = std::min(ceiling_ft, base_ft);
      } else {
        ceiling_known = false;
      }
    }
    const size_t remaining = sizeof(report->clouds) - clouds_used;
    int written = snprintf(report->clouds + clouds_used, remaining, "%s",
                           cover);
    if (written > 0) {
      clouds_used = std::min(sizeof(report->clouds) - 1,
                             clouds_used + static_cast<size_t>(written));
    }
    float base_ft = 0.0f;
    if (strcmp(cover, "CLR") != 0 && strcmp(cover, "SKC") != 0 &&
        strcmp(cover, "NCD") != 0 && strcmp(cover, "NSC") != 0 &&
        parseTextNumber(tsvValue(fields, count, columns.sky_base[i]),
                        &base_ft)) {
      const size_t remaining = sizeof(report->clouds) - clouds_used;
      written = snprintf(report->clouds + clouds_used, remaining, "%03ld",
                         lroundf(base_ft / 100.0f) % 1000);
      if (written > 0) {
        clouds_used = std::min(sizeof(report->clouds) - 1,
                               clouds_used + static_cast<size_t>(written));
      }
    }
  }

  float latitude = 0.0f;
  float longitude = 0.0f;
  if (parseTextNumber(tsvValue(fields, count, columns.latitude), &latitude) &&
      parseTextNumber(tsvValue(fields, count, columns.longitude), &longitude) &&
      latitude >= -90.0f && latitude <= 90.0f && longitude >= -180.0f &&
      longitude <= 180.0f) {
    report->latitude_deg = latitude;
    report->longitude_deg = longitude;
    report->has_location = true;
  }
  if (parseTextNumber(tsvValue(fields, count, columns.elevation), &value)) {
    const long elevation_ft = lroundf(value * 3.28084f);
    if (elevation_ft >= -1500 && elevation_ft <= 30000) {
      report->elevation_ft = static_cast<int32_t>(elevation_ft);
      report->has_elevation = true;
    }
  }

  float visibility_sm = 0.0f;
  const bool visibility_known =
      parseTextNumber(tsvValue(fields, count, columns.visibility),
                      &visibility_sm);
  if (visibility_known && clouds_known &&
      (!ceiling_layer || ceiling_known)) {
    if (visibility_sm < 1.0f || ceiling_ft < 500.0f) {
      strlcpy(report->category, "LIFR", sizeof(report->category));
    } else if (visibility_sm < 3.0f || ceiling_ft < 1000.0f) {
      strlcpy(report->category, "IFR", sizeof(report->category));
    } else if (visibility_sm <= 5.0f || ceiling_ft <= 3000.0f) {
      strlcpy(report->category, "MVFR", sizeof(report->category));
    } else {
      strlcpy(report->category, "VFR", sizeof(report->category));
    }
  }
}

bool fetchAviationWeatherReports(const Configuration& config, bool* present,
                                 bool* progress_counted) {
  JsonDocument filter;
  filter[0]["icaoId"] = true;
  filter[0]["name"] = true;
  filter[0]["fltCat"] = true;
  filter[0]["rawOb"] = true;
  filter[0]["obsTime"] = true;
  filter[0]["wdir"] = true;
  filter[0]["wspd"] = true;
  filter[0]["wgst"] = true;
  filter[0]["visib"] = true;
  filter[0]["temp"] = true;
  filter[0]["dewp"] = true;
  filter[0]["altim"] = true;
  filter[0]["wxString"] = true;
  filter[0]["lat"] = true;
  filter[0]["lon"] = true;
  filter[0]["elev"] = true;
  filter[0]["clouds"][0]["cover"] = true;
  filter[0]["clouds"][0]["base"] = true;
  JsonDocument doc;
  String ids;
  for (size_t i = 0; i < config.count; ++i) {
    if (i > 0) {
      ids += ',';
    }
    ids += config.airports[i];
  }
  const String url =
      String("https://aviationweather.gov/api/data/metar?ids=") + ids +
      "&format=json";
  if (!requestJson(url, doc, &filter) || !doc.is<JsonArray>()) {
    return false;
  }

  for (JsonObjectConst object : doc.as<JsonArrayConst>()) {
    if (!object["rawOb"].is<const char*>()) {
      continue;
    }
    Report candidate;
    decodeReport(object, &candidate);
    for (size_t i = 0; i < config.count; ++i) {
      if (strcmp(candidate.ident, config.airports[i]) != 0) {
        continue;
      }
      if (!present[i] ||
          candidate.observed_unix > s_fresh_reports[i].observed_unix) {
        if (candidate.name[0] == '\0') {
          strlcpy(candidate.name, candidate.ident, sizeof(candidate.name));
        }
        s_fresh_reports[i] = candidate;
        present[i] = true;
      }
      if (!progress_counted[i]) {
        progress_counted[i] = true;
        advanceRefreshProgress();
      }
      break;
    }
  }
  return true;
}

bool fetchIemReports(const Configuration& config, bool* present,
                     bool* progress_counted) {
  if (WiFi.status() != WL_CONNECTED) {
    return false;
  }
  const uint32_t free_heap = ESP.getFreeHeap();
  if (free_heap < kMinHeapForTlsBytes) {
    PR_SERIAL.printf("metar: skipping IEM TLS, low heap (%u bytes)\n", free_heap);
    return false;
  }
  const uint32_t largest_block =
      heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
  if (largest_block < kMinLargestBlockForTlsBytes) {
    PR_SERIAL.printf(
        "metar: skipping IEM TLS, fragmented heap (largest=%u free=%u)\n",
        largest_block, free_heap);
    return false;
  }

  String ids;
  for (size_t i = 0; i < config.count; ++i) {
    if (i > 0) {
      ids += ',';
    }
    ids += config.airports[i];
  }
  const String url =
      String("https://mesonet.agron.iastate.edu/cgi-bin/request/asos.py?station=") +
      ids +
      "&data=tmpf,dwpf,drct,sknt,gust,vsby,alti,wxcodes,skyc1,skyl1,skyc2,skyl2,skyc3,skyl3,skyc4,skyl4,metar"
      "&hours=1&report_type=1,3,4&tz=UTC&latlon=yes&elev=yes&format=tdf";

  services::PersistentStorageLock lock;
  WiFiClientSecure client;
  client.setInsecure();
  client.setTimeout(kRequestTimeoutMs);
  client.setHandshakeTimeout(kTlsHandshakeTimeoutSec);

  HTTPClient http;
  http.useHTTP10(true);
  if (!http.begin(client, url)) {
    PR_SERIAL.println("metar: could not begin IEM request");
    return false;
  }
  http.addHeader("Accept", "text/plain");
  http.addHeader("Accept-Encoding", "identity");
  http.setConnectTimeout(kConnectTimeoutMs);
  http.setTimeout(kRequestTimeoutMs);
  http.setReuse(false);

  const int status = http.GET();
  if (status != HTTP_CODE_OK) {
    PR_SERIAL.printf("metar: IEM HTTP %d\n", status);
    http.end();
    return false;
  }

  constexpr size_t kIemMaxColumns = 32;
  constexpr size_t kIemLineSize = 768;
  char line[kIemLineSize];
  IemColumns columns;
  bool header_found = false;
  Stream* stream = http.getStreamPtr();
  if (stream == nullptr) {
    PR_SERIAL.println("metar: IEM response stream unavailable");
    http.end();
    return false;
  }
  while (http.connected() || stream->available()) {
    size_t length = stream->readBytesUntil('\n', line, sizeof(line) - 1);
    if (length == 0) {
      if (!http.connected() || stream->available() == 0) {
        break;
      }
      continue;
    }
    line[length] = '\0';
    if (length > 0 && line[length - 1] == '\r') {
      line[--length] = '\0';
    }
    if (line[0] == '#') {
      continue;
    }

    char* fields[kIemMaxColumns];
    const size_t count = splitTsv(line, fields, kIemMaxColumns);
    if (count == 0) {
      continue;
    }
    if (!header_found) {
      if (strcmp(fields[0], "station") != 0) {
        continue;
      }
      columns = mapIemColumns(fields, count);
      header_found = columns.station >= 0 && columns.valid >= 0 &&
                     columns.metar >= 0;
      continue;
    }

    char ident[5];
    const char* raw = tsvValue(fields, count, columns.metar);
    uint32_t observed_unix = 0;
    if (!parseMetarIdentifier(raw, ident) ||
        !parseUtcTimestamp(tsvValue(fields, count, columns.valid),
                           &observed_unix)) {
      continue;
    }
    for (size_t i = 0; i < config.count; ++i) {
      if (strcmp(ident, config.airports[i]) != 0) {
        continue;
      }
      Report candidate;
      decodeIemReport(fields, count, columns, ident, observed_unix,
                      &candidate);
      if (!present[i] ||
          candidate.observed_unix > s_fresh_reports[i].observed_unix) {
        if (s_fresh_reports[i].name[0] != '\0' &&
            strcmp(s_fresh_reports[i].name, ident) != 0) {
          strlcpy(candidate.name, s_fresh_reports[i].name,
                  sizeof(candidate.name));
        }
        s_fresh_reports[i] = candidate;
        present[i] = true;
      }
      if (!progress_counted[i]) {
        progress_counted[i] = true;
        advanceRefreshProgress();
      }
      break;
    }
  }
  http.end();
  if (!header_found) {
    PR_SERIAL.println("metar: IEM response missing expected TDF header");
  }
  return header_found;
}

void enrichMissingAirportNames(const Configuration& config,
                               const bool* present) {
  String ids;
  size_t missing_count = 0;
  for (size_t i = 0; i < config.count; ++i) {
    if (!present[i]) {
      continue;
    }
    const Report& report = s_fresh_reports[i];
    if (report.name[0] != '\0' && strcmp(report.name, report.ident) != 0) {
      continue;
    }
    if (ids.length() > 0) {
      ids += ',';
    }
    ids += config.airports[i];
    ++missing_count;
  }
  if (missing_count == 0) {
    return;
  }

  JsonDocument filter;
  filter[0]["icaoId"] = true;
  filter[0]["site"] = true;
  filter[0]["state"] = true;
  JsonDocument doc;
  const String url =
      String("https://aviationweather.gov/api/data/stationinfo?ids=") + ids +
      "&format=json";
  if (!requestJson(url, doc, &filter) || !doc.is<JsonArray>()) {
    PR_SERIAL.printf("metar: airport names unavailable for %u stations\n",
                     static_cast<unsigned>(missing_count));
    return;
  }

  size_t enriched_count = 0;
  for (JsonObjectConst station : doc.as<JsonArrayConst>()) {
    const char* ident = station["icaoId"] | "";
    const char* site = station["site"] | "";
    const char* state = station["state"] | "";
    if (ident[0] == '\0' || site[0] == '\0') {
      continue;
    }
    for (size_t i = 0; i < config.count; ++i) {
      if (!present[i] || strcmp(ident, config.airports[i]) != 0) {
        continue;
      }
      Report& report = s_fresh_reports[i];
      if (report.name[0] != '\0' && strcmp(report.name, report.ident) != 0) {
        break;
      }
      if (state[0] != '\0') {
        snprintf(report.name, sizeof(report.name), "%s, %s", site, state);
      } else {
        strlcpy(report.name, site, sizeof(report.name));
      }
      ++enriched_count;
      break;
    }
  }
  if (enriched_count < missing_count) {
    PR_SERIAL.printf("metar: airport names resolved for %u/%u stations\n",
                     static_cast<unsigned>(enriched_count),
                     static_cast<unsigned>(missing_count));
  }
}

bool fetchSelectedReports() {
  Configuration config;
  if (s_mutex == nullptr ||
      xSemaphoreTake(s_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
    return false;
  }
  config = s_configuration;
  xSemaphoreGive(s_mutex);
  if (config.count == 0 || WiFi.status() != WL_CONNECTED) {
    return false;
  }

  memset(s_fresh_reports, 0, sizeof(s_storage->fresh_reports));
  bool present[kMaxSelectedAirports] = {};
  bool progress_counted[kMaxSelectedAirports] = {};
  const bool aviation_succeeded =
      fetchAviationWeatherReports(config, present, progress_counted);
  const bool iem_succeeded = fetchIemReports(config, present, progress_counted);
  if (!aviation_succeeded && !iem_succeeded) {
    return false;
  }
  enrichMissingAirportNames(config, present);

  const uint32_t received_ms = millis();
  const time_t received_time = time(nullptr);
  const uint32_t received_at_unix =
      received_time >= 1577836800 &&
              static_cast<uint64_t>(received_time) <= UINT32_MAX
          ? static_cast<uint32_t>(received_time)
          : 0;
  if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
    return false;
  }
  for (size_t i = 0; i < config.count; ++i) {
    if (present[i]) {
      appendHistory(s_fresh_reports[i], received_ms, received_at_unix);
    }
  }
  if (s_configuration.generation != config.generation) {
    xSemaphoreGive(s_mutex);
    return false;
  }
  for (size_t i = 0; i < config.count; ++i) {
    if (present[i]) {
      s_reports[i] = s_fresh_reports[i];
    } else {
      memset(&s_reports[i], 0, sizeof(s_reports[i]));
      strlcpy(s_reports[i].ident, config.airports[i], sizeof(s_reports[i].ident));
    }
  }
  s_last_refresh_ms = millis();
  xSemaphoreGive(s_mutex);
  return true;
}

void metarTask(void*) {
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    portENTER_CRITICAL(&s_refresh_mux);
    const bool refresh_pending = s_pending;
    portEXIT_CRITICAL(&s_refresh_mux);
    if (refresh_pending) {
      const bool refresh_succeeded = fetchSelectedReports();
      const uint32_t stack_headroom =
          static_cast<uint32_t>(uxTaskGetStackHighWaterMark(nullptr));
      if (stack_headroom < kMinMetarTaskStackHeadroomBytes) {
        PR_SERIAL.printf("metar: low fetch-task stack headroom (%u bytes)\n",
                         stack_headroom);
      }
      bool notify_refresh = false;
      portENTER_CRITICAL(&s_refresh_mux);
      if (s_refresh_after_pending && s_task != nullptr) {
        s_refresh_after_pending = false;
        s_pending = true;
        s_last_attempt_ms = millis();
        s_has_attempted_refresh = true;
        s_refresh_completed_reports = 0;
        s_refresh_total_reports =
            static_cast<uint8_t>(s_configuration.count);
        s_refresh_finished = false;
        s_refresh_succeeded = false;
        notify_refresh = true;
      } else {
        s_refresh_after_pending = false;
        s_pending = false;
        s_refresh_finished = true;
        s_refresh_succeeded = refresh_succeeded;
      }
      portEXIT_CRITICAL(&s_refresh_mux);
      if (notify_refresh) {
        xTaskNotifyGive(s_task);
      }
    }

    bool weather_pending = false;
    if (s_airport_weather_mutex != nullptr &&
        xSemaphoreTake(s_airport_weather_mutex, portMAX_DELAY) == pdTRUE) {
      weather_pending = s_airport_weather_requested;
      s_airport_weather_requested = false;
      xSemaphoreGive(s_airport_weather_mutex);
    }
    if (weather_pending) {
      processAirportWeather();
    }
  }
}

bool requestRefresh(bool force = false) {
  bool notify = false;
  TaskHandle_t task = nullptr;
  portENTER_CRITICAL(&s_refresh_mux);
  if (s_task == nullptr || s_configuration.count == 0) {
    if (s_configuration.count == 0) {
      s_refresh_after_pending = false;
    }
    portEXIT_CRITICAL(&s_refresh_mux);
    return false;
  }
  if (s_pending) {
    if (force) {
      s_refresh_after_pending = true;
    }
    portEXIT_CRITICAL(&s_refresh_mux);
    return force;
  }
  const unsigned long now = millis();
  if (!force && s_has_attempted_refresh &&
      static_cast<unsigned long>(now - s_last_attempt_ms) <
          kRefreshIntervalMs) {
    portEXIT_CRITICAL(&s_refresh_mux);
    return false;
  }
  s_pending = true;
  s_last_attempt_ms = now;
  s_has_attempted_refresh = true;
  s_refresh_completed_reports = 0;
  s_refresh_total_reports = static_cast<uint8_t>(s_configuration.count);
  s_refresh_finished = false;
  s_refresh_succeeded = false;
  task = s_task;
  notify = true;
  portEXIT_CRITICAL(&s_refresh_mux);
  if (notify) {
    xTaskNotifyGive(task);
  }
  return notify;
}

}  // namespace

void init() {
  if (s_storage == nullptr) {
    void* memory = heap_caps_malloc(sizeof(MetarStorage),
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (memory == nullptr) {
      PR_SERIAL.println("metar: PSRAM unavailable for report storage; trying internal RAM");
      memory = heap_caps_malloc(sizeof(MetarStorage),
                                MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (memory == nullptr) {
      PR_SERIAL.println("metar: failed to allocate report storage");
      return;
    }
    s_storage = new (memory) MetarStorage{};
    s_reports = s_storage->reports;
    s_fresh_reports = s_storage->fresh_reports;
    s_history = s_storage->history;
  }
  if (s_airport_weather_mutex == nullptr) {
    s_airport_weather_mutex = xSemaphoreCreateMutex();
  }
  if (s_mutex == nullptr) {
    s_mutex = xSemaphoreCreateMutex();
    if (s_mutex == nullptr) {
      PR_SERIAL.println("metar: failed to create configuration mutex");
      return;
    }
  }
  Preferences prefs;
  Configuration loaded;
  if (prefs.begin(kPrefsNamespace, true)) {
    strlcpy(loaded.base, prefs.getString(kPrefsBaseKey, "").c_str(),
            sizeof(loaded.base));
    loaded.metar_dwell_seconds =
        prefs.getUChar(kPrefsMetarDwellKey, kDefaultMetarDwellSeconds);
    loaded.radar_dwell_seconds =
        prefs.getUShort(kPrefsRadarDwellKey, kDefaultRadarDwellSeconds);
    const String list = prefs.getString(kPrefsAirportsKey, "");
    size_t start = 0;
    while (start < list.length() && loaded.count < kMaxSelectedAirports) {
      const int comma = list.indexOf(',', start);
      const size_t end = comma < 0 ? list.length() : static_cast<size_t>(comma);
      if (end - start == 4) {
        char ident[5];
        list.substring(start, end).toCharArray(ident, sizeof(ident));
        uppercaseIdent(ident);
        if (validIdent(ident)) {
          strlcpy(loaded.airports[loaded.count++], ident, sizeof(ident));
        }
      }
      if (comma < 0) {
        break;
      }
      start = static_cast<size_t>(comma + 1);
    }
    prefs.end();
  }
  if (loaded.metar_dwell_seconds < kMinMetarDwellSeconds ||
      loaded.metar_dwell_seconds > kMaxMetarDwellSeconds) {
    loaded.metar_dwell_seconds = kDefaultMetarDwellSeconds;
  }
  if (loaded.radar_dwell_seconds < kMinRadarDwellSeconds ||
      loaded.radar_dwell_seconds > kMaxRadarDwellSeconds) {
    loaded.radar_dwell_seconds = kDefaultRadarDwellSeconds;
  }
  loaded.generation = 1;
  s_configuration = loaded;
  if (s_task == nullptr) {
    if (xTaskCreatePinnedToCore(metarTask, "metar_fetch",
                                kMetarTaskStackBytes, nullptr, 1, &s_task,
                                0) != pdPASS) {
      s_task = nullptr;
      PR_SERIAL.println("metar: failed to create fetch task");
    }
  }
}

int findAirportWeatherCache(AirportWeatherKind kind, const char* ident) {
  for (size_t i = 0; i < kMaxSelectedAirports * 2; ++i) {
    const AirportWeatherResult* result = s_airport_weather_cache[i].result;
    if (result != nullptr && result->kind == kind &&
        strcmp(result->ident, ident) == 0) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

bool cachedTafExpired(const AirportWeatherResult& result) {
  const time_t now = time(nullptr);
  return result.kind == AirportWeatherKind::kTaf &&
         result.status == AirportWeatherStatus::kReady &&
         result.valid_to != 0 && now >= 1577836800 &&
         static_cast<uint64_t>(now) >= result.valid_to;
}

bool startAirportWeatherRequest(AirportWeatherKind kind, const Report& report,
                                bool force) {
  if (s_airport_weather_mutex == nullptr || s_task == nullptr ||
      !validIdent(report.ident) ||
      xSemaphoreTake(s_airport_weather_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
    return false;
  }
  int slot = findAirportWeatherCache(kind, report.ident);
  const unsigned long now = millis();
  if (slot >= 0 && !force) {
    AirportWeatherCacheEntry& entry = s_airport_weather_cache[slot];
    entry.last_used_ms = now;
    if (report.has_location) {
      entry.latitude_deg = report.latitude_deg;
      entry.longitude_deg = report.longitude_deg;
      entry.has_location = true;
    }
    if (entry.attempted &&
        static_cast<unsigned long>(now - entry.last_attempt_ms) <
            kAirportWeatherRefreshMs &&
        !cachedTafExpired(*entry.result) &&
        (entry.result->status == AirportWeatherStatus::kReady ||
         entry.result->status == AirportWeatherStatus::kUnavailable)) {
      xSemaphoreGive(s_airport_weather_mutex);
      return true;
    }
  }
  if (s_airport_weather.status == AirportWeatherStatus::kPending) {
    xSemaphoreGive(s_airport_weather_mutex);
    return false;
  }
  if (s_airport_weather_work == nullptr) {
    void* memory = heap_caps_malloc(sizeof(AirportWeatherResult),
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (memory == nullptr) {
      xSemaphoreGive(s_airport_weather_mutex);
      PR_SERIAL.println("metar: airport weather work buffer allocation failed");
      return false;
    }
    s_airport_weather_work = new (memory) AirportWeatherResult();
  }
  if (slot < 0) {
    unsigned long oldest_age = 0;
    for (size_t i = 0; i < kMaxSelectedAirports * 2; ++i) {
      AirportWeatherCacheEntry& candidate = s_airport_weather_cache[i];
      if (candidate.result == nullptr) {
        slot = static_cast<int>(i);
        break;
      }
      const unsigned long age = now - candidate.last_used_ms;
      if (slot < 0 || age > oldest_age) {
        slot = static_cast<int>(i);
        oldest_age = age;
      }
    }
    AirportWeatherCacheEntry& entry = s_airport_weather_cache[slot];
    if (entry.result == nullptr) {
      void* memory = heap_caps_malloc(sizeof(AirportWeatherResult),
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
      if (memory == nullptr) {
        xSemaphoreGive(s_airport_weather_mutex);
        PR_SERIAL.println("metar: airport weather cache allocation failed");
        return false;
      }
      entry.result = new (memory) AirportWeatherResult();
    } else {
      *entry.result = kEmptyAirportWeather;
    }
    entry.result->kind = kind;
    strlcpy(entry.result->ident, report.ident, sizeof(entry.result->ident));
    entry.has_location = false;
    entry.attempted = false;
    entry.last_attempt_ms = 0;
  }
  AirportWeatherCacheEntry& entry = s_airport_weather_cache[slot];
  if (report.has_location) {
    entry.latitude_deg = report.latitude_deg;
    entry.longitude_deg = report.longitude_deg;
    entry.has_location = true;
  }
  entry.last_used_ms = now;
  s_airport_weather_previous_attempt_ms = entry.last_attempt_ms;
  s_airport_weather_previously_attempted = entry.attempted;
  entry.last_attempt_ms = now;
  entry.attempted = true;
  s_airport_weather_slot = slot;
  s_airport_weather_report = report;
  if (!s_airport_weather_report.has_location && entry.has_location) {
    s_airport_weather_report.latitude_deg = entry.latitude_deg;
    s_airport_weather_report.longitude_deg = entry.longitude_deg;
    s_airport_weather_report.has_location = true;
  }
  s_airport_weather_cancelled = false;
  s_airport_weather = AirportWeatherRequest{};
  s_airport_weather.kind = kind;
  s_airport_weather.status = AirportWeatherStatus::kPending;
  strlcpy(s_airport_weather.ident, report.ident,
          sizeof(s_airport_weather.ident));
  s_airport_weather_requested = true;
  xSemaphoreGive(s_airport_weather_mutex);
  xTaskNotifyGive(s_task);
  return true;
}

bool requestAirportWeather(AirportWeatherKind kind, const Report& report) {
  return startAirportWeatherRequest(kind, report, false);
}

void cancelAirportWeather() {
  if (s_airport_weather_mutex == nullptr) {
    return;
  }
  if (xSemaphoreTake(s_airport_weather_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
    s_airport_weather_cancelled = true;
    xSemaphoreGive(s_airport_weather_mutex);
  }
}

void cancelAirportWeather(AirportWeatherKind kind, const char* ident) {
  if (ident == nullptr || s_airport_weather_mutex == nullptr) {
    return;
  }
  if (xSemaphoreTake(s_airport_weather_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
    if (s_airport_weather.status == AirportWeatherStatus::kPending &&
        s_airport_weather.kind == kind &&
        strcmp(s_airport_weather.ident, ident) == 0) {
      s_airport_weather_cancelled = true;
    }
    xSemaphoreGive(s_airport_weather_mutex);
  }
}

bool copyAirportWeather(AirportWeatherKind kind, const char* ident,
                        AirportWeatherResult* out) {
  if (out == nullptr || ident == nullptr || s_airport_weather_mutex == nullptr ||
      xSemaphoreTake(s_airport_weather_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
    return false;
  }
  const int slot = findAirportWeatherCache(kind, ident);
  if (s_airport_weather.status == AirportWeatherStatus::kPending &&
      s_airport_weather.kind == kind &&
      strcmp(s_airport_weather.ident, ident) == 0) {
    *out = kEmptyAirportWeather;
    out->kind = s_airport_weather.kind;
    out->status = s_airport_weather.status;
    strlcpy(out->ident, s_airport_weather.ident, sizeof(out->ident));
  } else if (slot >= 0) {
    *out = *s_airport_weather_cache[slot].result;
  } else {
    xSemaphoreGive(s_airport_weather_mutex);
    return false;
  }
  xSemaphoreGive(s_airport_weather_mutex);
  return true;
}

void pollAirportWeather() {
  static unsigned long last_scan_ms = 0;
  const unsigned long now = millis();
  if (s_airport_weather_mutex == nullptr ||
      static_cast<unsigned long>(now - last_scan_ms) < 5000UL) {
    return;
  }
  last_scan_ms = now;
  char selected[kMaxSelectedAirports][5] = {};
  const size_t count = selectedAirportCount();
  for (size_t i = 0; i < count; ++i) {
    selectedAirport(i, selected[i], sizeof(selected[i]));
  }
  if (xSemaphoreTake(s_airport_weather_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
    return;
  }
  if (s_airport_weather.status == AirportWeatherStatus::kPending) {
    xSemaphoreGive(s_airport_weather_mutex);
    return;
  }
  Report report;
  AirportWeatherKind kind = AirportWeatherKind::kForecast;
  size_t selected_index = 0;
  bool due = false;
  for (size_t i = 0; i < kMaxSelectedAirports * 2 && !due; ++i) {
    const AirportWeatherCacheEntry& entry = s_airport_weather_cache[i];
    if (entry.result == nullptr ||
        (!cachedTafExpired(*entry.result) && entry.attempted &&
         static_cast<unsigned long>(now - entry.last_attempt_ms) <
             kAirportWeatherRefreshMs)) {
      continue;
    }
    for (size_t j = 0; j < count; ++j) {
      if (strcmp(entry.result->ident, selected[j]) == 0) {
        strlcpy(report.ident, entry.result->ident, sizeof(report.ident));
        report.latitude_deg = entry.latitude_deg;
        report.longitude_deg = entry.longitude_deg;
        report.has_location = entry.has_location;
        kind = entry.result->kind;
        selected_index = j;
        due = true;
        break;
      }
    }
  }
  xSemaphoreGive(s_airport_weather_mutex);
  if (!due) {
    return;
  }
  Report latest;
  if (copyReport(selected_index, &latest) && latest.has_location &&
      strcmp(latest.ident, report.ident) == 0) {
    report = latest;
  }
  startAirportWeatherRequest(kind, report, true);
}

void poll() {
  if (s_configuration.count == 0 || WiFi.status() != WL_CONNECTED) {
    return;
  }
  pollAirportWeather();
  const unsigned long now = millis();
  const bool refresh_due =
      s_last_refresh_ms == 0
          ? (s_last_attempt_ms == 0 ||
             static_cast<unsigned long>(now - s_last_attempt_ms) >= kRetryIntervalMs)
          : (static_cast<unsigned long>(now - s_last_refresh_ms) >=
                 kRefreshIntervalMs &&
             (s_last_attempt_ms == 0 ||
              static_cast<unsigned long>(now - s_last_attempt_ms) >=
                  kRetryIntervalMs));
  if (refresh_due) {
    requestRefresh();
  }
}

bool refreshNow() {
  return requestRefresh(true);
}

bool refreshPending() { return s_pending; }

void getRefreshStatus(RefreshStatus* out_status) {
  if (out_status == nullptr) {
    return;
  }
  portENTER_CRITICAL(&s_refresh_mux);
  out_status->pending = s_pending;
  out_status->queued = s_refresh_after_pending;
  out_status->finished = s_refresh_finished;
  out_status->succeeded = s_refresh_succeeded;
  out_status->completed_reports = s_refresh_completed_reports;
  out_status->total_reports = s_refresh_total_reports;
  portEXIT_CRITICAL(&s_refresh_mux);
}

size_t historyCount() {
  if (s_mutex == nullptr ||
      xSemaphoreTake(s_mutex, portMAX_DELAY) != pdTRUE) {
    return 0;
  }
  pruneHistory(millis());
  const size_t count = s_history_count;
  xSemaphoreGive(s_mutex);
  return count;
}

bool copyHistoryEntry(size_t index, HistoryEntry* out_entry) {
  if (out_entry == nullptr || s_mutex == nullptr ||
      xSemaphoreTake(s_mutex, portMAX_DELAY) != pdTRUE) {
    return false;
  }
  const uint32_t now_ms = millis();
  pruneHistory(now_ms);
  if (index >= s_history_count) {
    xSemaphoreGive(s_mutex);
    return false;
  }
  const size_t oldest =
      (s_history_next + kHistoryCapacity - s_history_count) %
      kHistoryCapacity;
  const StoredHistoryEntry& stored =
      s_history[(oldest + index) % kHistoryCapacity];
  *out_entry = stored.entry;
  out_entry->received_age_seconds =
      static_cast<uint32_t>(now_ms - stored.received_ms) / 1000UL;
  if (out_entry->received_at_unix == 0) {
    const time_t current_time = time(nullptr);
    const uint32_t age = out_entry->received_age_seconds;
    if (current_time >= 1577836800 &&
        static_cast<uint64_t>(current_time) <= UINT32_MAX &&
        static_cast<uint64_t>(current_time) >=
            1577836800ULL + static_cast<uint64_t>(age)) {
      out_entry->received_at_unix =
          static_cast<uint32_t>(current_time) - age;
    }
  }
  xSemaphoreGive(s_mutex);
  return true;
}

const char* baseAirport() { return s_configuration.base; }

size_t selectedAirportCount() { return s_configuration.count; }

bool selectedAirport(size_t index, char* out_ident, size_t out_length) {
  if (index >= s_configuration.count || out_ident == nullptr || out_length < 5) {
    return false;
  }
  strlcpy(out_ident, s_configuration.airports[index], out_length);
  return true;
}

uint8_t metarDwellSeconds() { return s_configuration.metar_dwell_seconds; }

uint16_t radarDwellSeconds() { return s_configuration.radar_dwell_seconds; }

bool saveConfiguration(const char* base, const char* const* airports,
                       size_t airport_count, uint8_t metar_dwell_seconds,
                       uint16_t radar_dwell_seconds) {
  if (base == nullptr || strlen(base) != 4 ||
      (airport_count > 0 && airports == nullptr) ||
      airport_count > kMaxSelectedAirports ||
      metar_dwell_seconds < kMinMetarDwellSeconds ||
      metar_dwell_seconds > kMaxMetarDwellSeconds ||
      radar_dwell_seconds < kMinRadarDwellSeconds ||
      radar_dwell_seconds > kMaxRadarDwellSeconds) {
    return false;
  }

  Configuration next;
  strlcpy(next.base, base, sizeof(next.base));
  uppercaseIdent(next.base);
  if (!validIdent(next.base)) {
    return false;
  }
  next.count = airport_count;
  next.metar_dwell_seconds = metar_dwell_seconds;
  next.radar_dwell_seconds = radar_dwell_seconds;
  String csv;
  for (size_t i = 0; i < airport_count; ++i) {
    if (airports[i] == nullptr || strlen(airports[i]) != 4) {
      return false;
    }
    strlcpy(next.airports[i], airports[i], sizeof(next.airports[i]));
    uppercaseIdent(next.airports[i]);
    if (!validIdent(next.airports[i])) {
      return false;
    }
    for (size_t j = 0; j < i; ++j) {
      if (strcmp(next.airports[i], next.airports[j]) == 0) {
        return false;
      }
    }
    if (i > 0) {
      csv += ',';
    }
    csv += next.airports[i];
  }

  if (s_mutex == nullptr ||
      xSemaphoreTake(s_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
    return false;
  }
  next.generation = s_configuration.generation + 1;
  Preferences prefs;
  if (!prefs.begin(kPrefsNamespace, false)) {
    xSemaphoreGive(s_mutex);
    return false;
  }
  const bool saved = prefs.putString(kPrefsBaseKey, next.base) > 0 &&
                     (airport_count == 0
                          ? (!prefs.isKey(kPrefsAirportsKey) ||
                             prefs.remove(kPrefsAirportsKey))
                          : prefs.putString(kPrefsAirportsKey, csv) > 0) &&
                     prefs.putUChar(kPrefsMetarDwellKey, next.metar_dwell_seconds) > 0 &&
                     prefs.putUShort(kPrefsRadarDwellKey, next.radar_dwell_seconds) > 0;
  prefs.end();
  if (!saved) {
    xSemaphoreGive(s_mutex);
    return false;
  }

  s_configuration = next;
  memset(s_reports, 0, sizeof(s_storage->reports));
  s_last_refresh_ms = 0;
  xSemaphoreGive(s_mutex);
  requestRefresh(true);
  return true;
}

bool nearbyAirports(const char* base, NearbyAirport* airports,
                    size_t capacity, size_t* count) {
  if (capacity > kNearbyAirportCount) {
    capacity = kNearbyAirportCount;
  }
  return fillNearby(base, airports, capacity, count);
}

bool airportByIdent(const char* ident, NearbyAirport* airport) {
  char normalized[5];
  if (ident == nullptr || airport == nullptr ||
      strnlen(ident, sizeof(normalized)) != 4) {
    return false;
  }
  strlcpy(normalized, ident, sizeof(normalized));
  uppercaseIdent(normalized);
  if (!validIdent(normalized)) {
    return false;
  }

  JsonDocument filter;
  filter[0]["icaoId"] = true;
  filter[0]["site"] = true;
  filter[0]["lat"] = true;
  filter[0]["lon"] = true;
  filter[0]["siteType"] = true;
  JsonDocument doc;
  const String url = String("https://aviationweather.gov/api/data/stationinfo?ids=") +
                     normalized + "&format=json";
  if (!requestJson(url, doc, &filter) || !doc.is<JsonArray>()) {
    return false;
  }

  for (JsonObjectConst station : doc.as<JsonArrayConst>()) {
    const char* station_ident = station["icaoId"] | "";
    if (strcmp(station_ident, normalized) != 0 ||
        !isMetarStation(station["siteType"].as<JsonArrayConst>()) ||
        !station["lat"].is<double>() || !station["lon"].is<double>()) {
      continue;
    }
    memset(airport, 0, sizeof(*airport));
    strlcpy(airport->ident, normalized, sizeof(airport->ident));
    strlcpy(airport->name, station["site"] | "", sizeof(airport->name));
    airport->lat = station["lat"].as<double>();
    airport->lon = station["lon"].as<double>();
    return true;
  }
  return false;
}

bool copyReport(size_t index, Report* out_report) {
  if (out_report == nullptr || index >= kMaxSelectedAirports ||
      s_mutex == nullptr ||
      xSemaphoreTake(s_mutex, pdMS_TO_TICKS(50)) != pdTRUE) {
    return false;
  }
  const bool available = index < s_configuration.count;
  if (available) {
    *out_report = s_reports[index];
  }
  xSemaphoreGive(s_mutex);
  return available;
}

}  // namespace services::metar
