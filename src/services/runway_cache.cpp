#include "services/runway_cache.h"

#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <LittleFS.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>

#include "services/radar_location.h"
#include "services/persistent_storage.h"
#include "data/large_airports.h"
#include "ui/radar_range.h"
#include "ui/radar_theme.h"

namespace services::runway_cache {

#define LittleFS services::persistentStorage()
namespace {

constexpr char kPathPrefix[] = "/runway_slot_";
constexpr unsigned long kMinRequestIntervalMs = 60000UL;
constexpr uint32_t kErrorRetrySec = 60UL * 60UL;
constexpr uint32_t kCacheRefreshSec = 30UL * 24UL * 60UL * 60UL;
constexpr size_t kMaxSegments = 16;
constexpr float kKmPerDeg = 111.0f;

struct Segment {
  float lat_a;
  float lon_a;
  float lat_b;
  float lon_b;
};

struct CacheFile {
  uint32_t magic;
  uint8_t state;
  uint8_t count;
  uint32_t completed_unix;
  Segment segments[kMaxSegments];
};

constexpr uint32_t kMagic = 0x52574E5A;
Status s_status[services::location::kMaxSavedLocations] = {};
char s_last_error[services::location::kMaxSavedLocations][40] = {};
bool s_requested[services::location::kMaxSavedLocations] = {};
uint8_t s_priority_slot = services::location::kNoActiveSlot;
unsigned long s_last_request_ms = 0;
TaskHandle_t s_task = nullptr;

void setLastError(uint8_t slot, const char* detail) {
  if (slot >= services::location::kMaxSavedLocations) return;
  strlcpy(s_last_error[slot], detail != nullptr ? detail : "", sizeof(s_last_error[slot]));
}

void pathForSlot(uint8_t slot, char* out, size_t out_len) {
  snprintf(out, out_len, "%s%u.bin", kPathPrefix, static_cast<unsigned>(slot));
}

uint32_t currentUnix() {
  const time_t now = time(nullptr);
  return now > 1700000000 ? static_cast<uint32_t>(now) : 0;
}

bool writeCache(uint8_t slot, Status status_value, const Segment* segments, size_t count) {
  char path[32];
  pathForSlot(slot, path, sizeof(path));
  CacheFile cache{};
  cache.magic = kMagic;
  cache.state = static_cast<uint8_t>(status_value);
  cache.count = static_cast<uint8_t>(count > kMaxSegments ? kMaxSegments : count);
  cache.completed_unix = currentUnix();
  if (segments != nullptr && cache.count > 0) {
    memcpy(cache.segments, segments, static_cast<size_t>(cache.count) * sizeof(Segment));
  }
  services::PersistentStorageLock lock;
  File file = LittleFS.open(path, "w");
  if (!file) return false;
  const size_t written = file.write(reinterpret_cast<const uint8_t*>(&cache), sizeof(cache));
  file.close();
  return written == sizeof(cache);
}

bool readCache(uint8_t slot, CacheFile* cache) {
  if (cache == nullptr) return false;
  char path[32];
  pathForSlot(slot, path, sizeof(path));
  services::PersistentStorageLock lock;
  File file = LittleFS.open(path, "r");
  if (!file || file.size() != sizeof(CacheFile)) {
    if (file) file.close();
    return false;
  }
  const size_t read = file.read(reinterpret_cast<uint8_t*>(cache), sizeof(CacheFile));
  file.close();
  return read == sizeof(CacheFile) && cache->magic == kMagic && cache->count <= kMaxSegments;
}

String urlEncode(const char* source) {
  String encoded;
  for (const unsigned char* p = reinterpret_cast<const unsigned char*>(source); *p != '\0'; ++p) {
    if ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
        (*p >= '0' && *p <= '9') || *p == '-' || *p == '_' || *p == '.') {
      encoded += static_cast<char>(*p);
    } else {
      char hex[4];
      snprintf(hex, sizeof(hex), "%%%02X", *p);
      encoded += hex;
    }
  }
  return encoded;
}

// Serves runways from the bundled airport database so a new location does not
// need an Overpass round trip. Matches the nearest airport within kDbMatchKm.
Status runwaysFromDatabase(uint8_t slot) {
  const auto* locations = services::location::savedLocations();
  if (slot >= services::location::kMaxSavedLocations || !locations[slot].valid) {
    return Status::kNotFetched;
  }

  constexpr float kDbMatchKm = 5.0f;
  const float loc_lat = static_cast<float>(locations[slot].lat);
  const float loc_lon = static_cast<float>(locations[slot].lon);
  const float lon_scale = cosf(loc_lat * 3.14159265f / 180.0f);

  size_t best_idx = data::large_airports::kAirportCount;
  float best_km = kDbMatchKm;
  for (size_t i = 0; i < data::large_airports::kAirportCount; ++i) {
    const auto& airport = data::large_airports::kAirports[i];
    const float d_lat = (airport.lat_e7 / 1e7f - loc_lat) * kKmPerDeg;
    const float d_lon = (airport.lon_e7 / 1e7f - loc_lon) * kKmPerDeg * lon_scale;
    const float km = sqrtf(d_lat * d_lat + d_lon * d_lon);
    if (km < best_km) {
      best_km = km;
      best_idx = i;
    }
  }
  if (best_idx >= data::large_airports::kAirportCount) return Status::kNotFetched;

  Segment segments[kMaxSegments] = {};
  size_t count = 0;
  for (size_t i = 0; i < data::large_airports::kRunwayCount && count < kMaxSegments; ++i) {
    const auto& runway = data::large_airports::kRunways[i];
    if (runway.airport_idx != best_idx) continue;
    segments[count++] = {runway.le_lat_e7 / 1e7f, runway.le_lon_e7 / 1e7f,
                         runway.he_lat_e7 / 1e7f, runway.he_lon_e7 / 1e7f};
  }
  if (count == 0) return Status::kNotFetched;

  return writeCache(slot, Status::kReady, segments, count) ? Status::kReady
                                                           : Status::kNotFetched;
}

Status fetchRunways(uint8_t slot) {
  const auto* locations = services::location::savedLocations();
  if (slot >= services::location::kMaxSavedLocations || !locations[slot].valid) {
    setLastError(slot, "invalid slot");
    return Status::kError;
  }
  if (WiFi.status() != WL_CONNECTED) {
    setLastError(slot, "wifi disconnected");
    return Status::kError;
  }

  char query[192];
  snprintf(query, sizeof(query),
           "[out:json][timeout:15];way[aeroway=runway](around:5000,%.6f,%.6f);out geom;",
           locations[slot].lat, locations[slot].lon);
  services::PersistentStorageLock lock;
  WiFiClientSecure client;
  client.setInsecure();
  client.setTimeout(20000);
  client.setHandshakeTimeout(10);
  HTTPClient http;
  const String url = String("https://overpass-api.de/api/interpreter?data=") + urlEncode(query);
  if (!http.begin(client, url)) {
    setLastError(slot, "connect failed");
    return Status::kError;
  }
  http.setConnectTimeout(5000);
  http.setTimeout(20000);
  http.addHeader("Accept", "application/json");
  http.addHeader("Accept-Encoding", "identity");
  http.addHeader("User-Agent", "PlaneRadar/2.1 runway-cache");
  const int code = http.GET();
  if (code != HTTP_CODE_OK) {
    http.end();
    char detail[40];
    if (code > 0) {
      snprintf(detail, sizeof(detail), "http %d", code);
    } else {
      snprintf(detail, sizeof(detail), "http error %d", code);
    }
    setLastError(slot, detail);
    return Status::kError;
  }

  JsonDocument doc;
  const DeserializationError error = deserializeJson(doc, http.getStream());
  http.end();
  if (error) {
    char detail[40];
    snprintf(detail, sizeof(detail), "parse error: %s", error.c_str());
    setLastError(slot, detail);
    return Status::kError;
  }
  if (!doc["elements"].is<JsonArray>()) {
    setLastError(slot, "unexpected response");
    return Status::kError;
  }

  Segment segments[kMaxSegments] = {};
  size_t count = 0;
  for (JsonObject way : doc["elements"].as<JsonArray>()) {
    JsonArray geometry = way["geometry"].as<JsonArray>();
    if (geometry.size() < 2 || count >= kMaxSegments) continue;
    const JsonObject first = geometry[0];
    const JsonObject last = geometry[geometry.size() - 1];
    if (!first["lat"].is<float>() || !first["lon"].is<float>() ||
        !last["lat"].is<float>() || !last["lon"].is<float>()) continue;
    segments[count++] = {first["lat"].as<float>(), first["lon"].as<float>(),
                         last["lat"].as<float>(), last["lon"].as<float>()};
  }

  if (count == 0) {
    setLastError(slot, "no runways found nearby");
    return Status::kNoData;
  }
  if (!writeCache(slot, Status::kReady, segments, count)) {
    setLastError(slot, "cache write failed");
    return Status::kError;
  }
  setLastError(slot, "");
  return Status::kReady;
}

void worker(void*) {
  for (;;) {
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(60000));
    const uint8_t priority_slot = s_priority_slot;
    uint8_t slot = priority_slot;
    if (slot >= services::location::kMaxSavedLocations || !s_requested[slot]) {
      slot = services::location::kNoActiveSlot;
      for (uint8_t index = 0; index < services::location::kMaxSavedLocations; ++index) {
        if (s_requested[index]) {
          slot = index;
          break;
        }
      }
    }
    const bool is_priority_request = slot < services::location::kMaxSavedLocations &&
                                      slot == priority_slot;
    if (slot >= services::location::kMaxSavedLocations) {
      const uint32_t now = currentUnix();
      const uint8_t active_slot = services::location::activeLocationIndex();
      for (uint8_t pass = 0; pass < 2 && slot >= services::location::kMaxSavedLocations; ++pass) {
        for (uint8_t index = 0; index < services::location::kMaxSavedLocations; ++index) {
          const uint8_t candidate = pass == 0 ? active_slot : index;
          if (candidate >= services::location::kMaxSavedLocations ||
              (pass != 0 && candidate == active_slot)) continue;
          CacheFile cache{};
          if (!readCache(candidate, &cache) || now == 0 || cache.completed_unix == 0) continue;
          const Status cached_status = static_cast<Status>(cache.state);
          const uint32_t retry_after = cached_status == Status::kError ? kErrorRetrySec :
                                       (cached_status == Status::kReady || cached_status == Status::kNoData)
                                           ? kCacheRefreshSec : 0;
          if (retry_after > 0 && now - cache.completed_unix >= retry_after) {
            s_requested[candidate] = true;
            s_status[candidate] = Status::kPending;
            slot = candidate;
            break;
          }
        }
      }
    }
    if (slot >= services::location::kMaxSavedLocations) continue;
    if (runwaysFromDatabase(slot) == Status::kReady) {
      s_status[slot] = Status::kReady;
      s_requested[slot] = false;
      if (s_priority_slot == slot) s_priority_slot = services::location::kNoActiveSlot;
      for (uint8_t index = 0; index < services::location::kMaxSavedLocations; ++index) {
        if (s_requested[index]) {
          xTaskNotifyGive(s_task);
          break;
        }
      }
      continue;
    }
    if (WiFi.status() != WL_CONNECTED) {
      s_requested[slot] = true;
      s_status[slot] = Status::kPending;
      vTaskDelay(pdMS_TO_TICKS(15000));
      xTaskNotifyGive(s_task);
      continue;
    }
    const unsigned long elapsed = millis() - s_last_request_ms;
    if (!is_priority_request && s_last_request_ms != 0 && elapsed < kMinRequestIntervalMs) {
      vTaskDelay(pdMS_TO_TICKS(kMinRequestIntervalMs - elapsed));
    }
    s_requested[slot] = false;
    if (s_priority_slot == slot) s_priority_slot = services::location::kNoActiveSlot;
    s_status[slot] = fetchRunways(slot);
    if (s_status[slot] == Status::kError) {
      writeCache(slot, Status::kError, nullptr, 0);
    }
    s_last_request_ms = millis();
    for (uint8_t index = 0; index < services::location::kMaxSavedLocations; ++index) {
      if (s_requested[index]) {
        xTaskNotifyGive(s_task);
        break;
      }
    }
  }
}

void pointToScreen(float lat, float lon, int* x, int* y) {
  const float px_per_km = static_cast<float>(ui::radar::kGridOuterRadius) /
                          ui::radar::rangeCurrent().outer_km;
  double center_lat = 0.0;
  double center_lon = 0.0;
  services::location::displayPosition(&center_lat, &center_lon);
  const float east_km = (lon - static_cast<float>(center_lon)) * kKmPerDeg;
  const float north_km = (lat - static_cast<float>(center_lat)) * kKmPerDeg;
  *x = ui::radar::kCenterX + static_cast<int>(lroundf(east_km * px_per_km));
  *y = ui::radar::kCenterY - static_cast<int>(lroundf(north_km * px_per_km));
}

}  // namespace

void init() {
  for (uint8_t slot = 0; slot < services::location::kMaxSavedLocations; ++slot) {
    CacheFile cache{};
    if (readCache(slot, &cache)) {
      s_status[slot] = static_cast<Status>(cache.state);
    }
  }
  xTaskCreatePinnedToCore(worker, "runwayCache", 16384, nullptr, 1, &s_task, 0);
  const uint8_t active_slot = services::location::activeLocationIndex();
  requestSlot(active_slot, true);
  for (uint8_t slot = 0; slot < services::location::kMaxSavedLocations; ++slot) {
    if (slot != active_slot) requestSlot(slot);
  }
}

void invalidateSlot(uint8_t slot) {
  if (slot >= services::location::kMaxSavedLocations) return;
  char path[32];
  pathForSlot(slot, path, sizeof(path));
  services::PersistentStorageLock lock;
  LittleFS.remove(path);
  s_status[slot] = Status::kNotFetched;
  s_requested[slot] = false;
  setLastError(slot, "");
}

void requestSlot(uint8_t slot, bool priority, bool force) {
  const auto* locations = services::location::savedLocations();
  if (slot >= services::location::kMaxSavedLocations || !locations[slot].valid ||
  (!force && (s_status[slot] == Status::kReady || s_status[slot] == Status::kNoData))) return;
  s_requested[slot] = true;
  s_status[slot] = Status::kPending;
  setLastError(slot, "");
  if (priority) s_priority_slot = slot;
  if (s_task != nullptr) xTaskNotifyGive(s_task);
}

Status status(uint8_t slot) {
  return slot < services::location::kMaxSavedLocations ? s_status[slot] : Status::kError;
}

const char* lastErrorDetail(uint8_t slot) {
  return slot < services::location::kMaxSavedLocations ? s_last_error[slot] : "";
}

void drawActive(lgfx::LGFXBase& gfx) {
  const uint8_t slot = services::location::activeLocationIndex();
  CacheFile cache{};
  if (slot >= services::location::kMaxSavedLocations || !readCache(slot, &cache) ||
      static_cast<Status>(cache.state) != Status::kReady) return;
  for (uint8_t index = 0; index < cache.count; ++index) {
    int x0, y0, x1, y1;
    pointToScreen(cache.segments[index].lat_a, cache.segments[index].lon_a, &x0, &y0);
    pointToScreen(cache.segments[index].lat_b, cache.segments[index].lon_b, &x1, &y1);
    gfx.drawWideLine(x0, y0, x1, y1, ui::radar::kRunwayLineHalfWidth,
                     ui::radar::kColorRunway);
  }
}

}  // namespace services::runway_cache
