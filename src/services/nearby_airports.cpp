#include "services/nearby_airports.h"
#include "services/nearby_airports_associate.h"
#include "services/nearby_airports_bounds.h"
#include "services/nearby_airports_parse.h"
#include "services/nearby_airports_plan.h"

#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <LittleFS.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <esp_heap_caps.h>
#include <mbedtls/ssl.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "config.h"
#include "services/persistent_storage.h"
#include "services/radar_location.h"
#include "ui/radar_range.h"

namespace services::nearby_airports {
namespace {

constexpr uint32_t kMagic = 0x46414131;
constexpr size_t kMaxFeatures = 5000;
constexpr size_t kBatchAirports = 40;
constexpr int kPageSize = 100;
constexpr size_t kReserveBytes = 256 * 1024;
constexpr char kAirportUrl[] =
    "https://services6.arcgis.com/ssFJjBXIUyZDrSYZ/arcgis/rest/services/US_Airport/FeatureServer/0/query";
constexpr char kRunwayUrl[] =
    "https://services6.arcgis.com/ssFJjBXIUyZDrSYZ/arcgis/rest/services/Runways/FeatureServer/0/query";
constexpr char kUsWhere[] =
    "OPERSTATUS='OPERATIONAL' AND COUNTRY IN ('UNITED STATES','GUAM','AMERICAN SAMOA',"
    "'NORTHERN MARIANA IS','US MISC PACIFIC IS','MIDWAY ISLANDS','WAKE ISLAND','--PUERTO RICO')";

struct Key {
  int32_t lat;
  int32_t lon;
  uint8_t range;
};

struct Header {
  uint32_t magic;
  int32_t lat;
  int32_t lon;
  uint32_t count;
  uint8_t range;
};

struct FeatureBuffer {
  Feature* data = nullptr;
  size_t count = 0;
  ~FeatureBuffer() { heap_caps_free(data); }
  bool allocate() {
    data = static_cast<Feature*>(
        heap_caps_malloc(kMaxFeatures * sizeof(Feature), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    return data != nullptr;
  }
  void swap(FeatureBuffer& other) {
    std::swap(data, other.data);
    std::swap(count, other.count);
  }
};

class PsramAllocator : public ArduinoJson::Allocator {
 public:
  void* allocate(size_t size) override {
    return heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  }
  void deallocate(void* pointer) override { heap_caps_free(pointer); }
  void* reallocate(void* pointer, size_t size) override {
    return heap_caps_realloc(pointer, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  }
};

PsramAllocator s_allocator;
SemaphoreHandle_t s_mutex = nullptr;
TaskHandle_t s_task = nullptr;
Key s_desired{};
Key s_loaded{};
bool s_has_desired = false;
bool s_has_loaded = false;
uint32_t s_generation = 0;
unsigned long s_last_failure_ms = 0;
unsigned int s_failures = 0;
Status s_status = Status::kPending;
char s_error[64] = "";
FeatureBuffer s_features;

bool sameCenter(const Key& a, const Key& b) {
  return a.lat == b.lat && a.lon == b.lon;
}

void cachePath(const Key& key, char* out, size_t size) {
  snprintf(out, size, "/faa_%ld_%ld.bin", static_cast<long>(key.lat),
           static_cast<long>(key.lon));
}

String encodeQuery(const char* query) {
  String result;
  for (const unsigned char* p = reinterpret_cast<const unsigned char*>(query);
       *p != '\0'; ++p) {
    if ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
        (*p >= '0' && *p <= '9') || *p == '-' || *p == '_' || *p == '.') {
      result += static_cast<char>(*p);
    } else {
      char encoded[4];
      snprintf(encoded, sizeof(encoded), "%%%02X", *p);
      result += encoded;
    }
  }
  return result;
}

bool readCache(const Key& key, FeatureBuffer& features, int* range,
               char* error, size_t error_size) {
  char path[48];
  cachePath(key, path, sizeof(path));
  PersistentStorageLock lock;
  auto& fs = persistentStorage();
  if (!fs.exists(path)) {
    *range = -1;
    return true;
  }
  File file = fs.open(path, "r");
  Header header{};
  if (!file || file.read(reinterpret_cast<uint8_t*>(&header), sizeof(header)) != sizeof(header) ||
      header.magic != kMagic || header.lat != key.lat || header.lon != key.lon ||
      header.range >= ui::radar::kRangePresetCount || header.count > kMaxFeatures ||
      file.size() != sizeof(header) + header.count * sizeof(Feature)) {
    snprintf(error, error_size, "Invalid FAA airport cache");
    return false;
  }
  features.count = header.count;
  const size_t bytes = features.count * sizeof(Feature);
  if (bytes != 0 && file.read(reinterpret_cast<uint8_t*>(features.data), bytes) != bytes) {
    snprintf(error, error_size, "Unable to read FAA airport cache");
    return false;
  }
  for (size_t i = 0; i < features.count; ++i) features.data[i].pending = false;
  *range = header.range;
  return true;
}

bool writeCache(const Key& key, const FeatureBuffer& features,
                char* error, size_t error_size) {
  char path[48];
  char temp[52];
  cachePath(key, path, sizeof(path));
  snprintf(temp, sizeof(temp), "%s.tmp", path);
  PersistentStorageLock lock;
  auto& fs = persistentStorage();
  const size_t bytes = features.count * sizeof(Feature);
  if (fs.totalBytes() - fs.usedBytes() < bytes + sizeof(Header) + kReserveBytes) {
    snprintf(error, error_size, "Not enough data storage for airport cache");
    return false;
  }
  File file = fs.open(temp, "w");
  if (!file) {
    snprintf(error, error_size, "Unable to create airport cache");
    return false;
  }
  const Header header{kMagic, key.lat, key.lon,
                      static_cast<uint32_t>(features.count), key.range};
  const bool written =
      file.write(reinterpret_cast<const uint8_t*>(&header), sizeof(header)) == sizeof(header) &&
      (bytes == 0 || file.write(reinterpret_cast<const uint8_t*>(features.data), bytes) == bytes);
  file.close();
  if (!written || !fs.rename(temp, path)) {
    fs.remove(temp);
    snprintf(error, error_size, "Unable to save airport cache");
    return false;
  }
  return true;
}

bool containsFeature(const FeatureBuffer& features, const Feature& candidate) {
  for (size_t i = 0; i < features.count; ++i) {
    if (features.data[i].runway == candidate.runway &&
        memcmp(features.data[i].id, candidate.id, sizeof(candidate.id)) == 0) return true;
  }
  return false;
}

bool fetchPage(const String& url, bool runways, FeatureBuffer& features,
               bool* more, size_t* returned, char* error, size_t error_size) {
  if (WiFi.status() != WL_CONNECTED) {
    snprintf(error, error_size, "Wi-Fi disconnected");
    return false;
  }
  if (ESP.getFreeHeap() < 45000 ||
      heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < 20000) {
    snprintf(error, error_size, "Insufficient memory for FAA lookup");
    return false;
  }
  PersistentStorageLock lock;
  WiFiClientSecure client;
  client.setInsecure();
  client.setTimeout(40000);
  client.setHandshakeTimeout(10);
  HTTPClient http;
  http.useHTTP10(true);
  if (!http.begin(client, url)) {
    snprintf(error, error_size, "FAA service connection failed");
    return false;
  }
  http.setConnectTimeout(5000);
  http.setTimeout(40000);
  http.addHeader("Accept", "application/json");
  http.addHeader("Accept-Encoding", "identity");
  http.addHeader("User-Agent", "PlaneRadar/2.1 nearby-airports");
  const int code = http.GET();
  if (code != HTTP_CODE_OK) {
    if (code == HTTPC_ERROR_CONNECTION_REFUSED) {
      char tls_message[96] = "";
      const int tls_error = client.lastError(tls_message, sizeof(tls_message));
      if (tls_error == MBEDTLS_ERR_SSL_ALLOC_FAILED)
        snprintf(error, error_size, "Insufficient memory for FAA TLS");
      else
        snprintf(error, error_size, "FAA connection failed (%d)", tls_error);
      PR_SERIAL.printf("FAA connection failed: %d (%s)\n", tls_error, tls_message);
    } else {
      snprintf(error, error_size, "FAA service HTTP %d", code);
    }
    http.end();
    return false;
  }
  JsonDocument filter;
  filter["error"] = true;
  filter["exceededTransferLimit"] = true;
  filter["features"][0]["attributes"] = true;
  filter["features"][0]["geometry"] = true;
  JsonDocument doc(&s_allocator);
  const DeserializationError parse_error =
      deserializeJson(doc, http.getStream(), DeserializationOption::Filter(filter));
  http.end();
  if (parse_error || !doc["features"].is<JsonArray>() || !doc["error"].isNull()) {
    snprintf(error, error_size, "FAA service response incomplete");
    return false;
  }
  const JsonArrayConst rows = doc["features"].as<JsonArrayConst>();
  *returned = rows.size();
  *more = doc["exceededTransferLimit"] | false;
  if (*more && *returned == 0) {
    snprintf(error, error_size, "FAA service pagination incomplete");
    return false;
  }
  for (JsonObjectConst row : rows) {
    Feature feature{};
    if (runways) {
      if (!detail::runwayFeature(row, &feature)) {
        snprintf(error, error_size, "FAA service returned invalid runway link");
        return false;
      }
      if (!feature.has_geometry)
        PR_SERIAL.println("FAA runway has no usable geometry");
    } else {
      if (!detail::airportFeature(row, &feature)) {
        snprintf(error, error_size, "FAA service returned invalid airport");
        return false;
      }
    }
    if (containsFeature(features, feature)) continue;
    if (features.count >= kMaxFeatures) {
      snprintf(error, error_size, "Too many nearby airport features");
      return false;
    }
    features.data[features.count++] = feature;
  }
  return true;
}

bool fetchAllPages(const String& base, bool runways, FeatureBuffer& features,
                   char* error, size_t error_size) {
  int offset = 0;
  bool more = false;
  do {
    const String url = base + "&resultOffset=" + String(offset) +
                       "&resultRecordCount=" + String(kPageSize) +
                       "&orderByFields=OBJECTID%20ASC";
    size_t returned = 0;
    if (!fetchPage(url, runways, features, &more, &returned, error, error_size)) return false;
    offset += static_cast<int>(returned);
  } while (more);
  return true;
}

bool fetchAirports(const Key& key, int previous_range, FeatureBuffer& features,
                   char* error, size_t error_size) {
  detail::Bounds bounds[8];
  const double outer = ui::radar::kRangePresets[key.range].outer_km;
  const double inner = previous_range < 0 ? 0 :
      ui::radar::kRangePresets[previous_range].outer_km;
  const size_t count = detail::coverageBounds(key.lat / 1e6, key.lon / 1e6,
                                               outer, inner, bounds);
  for (size_t i = 0; i < count; ++i) {
    char geometry[128];
    snprintf(geometry, sizeof(geometry), "%.7f,%.7f,%.7f,%.7f",
             bounds[i].west, bounds[i].south, bounds[i].east, bounds[i].north);
    const String url = String(kAirportUrl) + "?f=json&where=" + encodeQuery(kUsWhere) +
        "&geometry=" + encodeQuery(geometry) +
        "&geometryType=esriGeometryEnvelope&inSR=4326&outSR=4326"
        "&spatialRel=esriSpatialRelIntersects&returnGeometry=true"
        "&outFields=OBJECTID,GLOBAL_ID,IDENT,ICAO_ID,TYPE_CODE,PRIVATEUSE";
    if (!fetchAllPages(url, false, features, error, error_size)) return false;
  }
  return true;
}

bool fetchRunways(FeatureBuffer& features, char* error, size_t error_size) {
  size_t next = 0;
  while (next < features.count) {
    size_t indices[kBatchAirports];
    size_t count = 0;
    String where = "AIRPORT_ID IN (";
    while (next < features.count && count < kBatchAirports) {
      Feature& feature = features.data[next];
      if (!feature.runway && feature.pending) {
        char id[37];
        detail::formatUuid(feature.id, id, sizeof(id));
        if (count != 0) where += ",";
        where += "'";
        where += id;
        where += "'";
        indices[count++] = next;
      }
      ++next;
    }
    if (count == 0) continue;
    where += ")";
    const String url = String(kRunwayUrl) + "?f=json&where=" + encodeQuery(where.c_str()) +
        "&outSR=4326&returnGeometry=true&outFields=OBJECTID,GLOBAL_ID,AIRPORT_ID,COMP_CODE";
    if (!fetchAllPages(url, true, features, error, error_size)) return false;
    for (size_t i = 0; i < count; ++i) features.data[indices[i]].pending = false;
  }
  return true;
}

void worker(void*) {
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    const Key key = s_desired;
    const uint32_t generation = s_generation;
    xSemaphoreGive(s_mutex);

    FeatureBuffer features;
    int range = -1;
    char error[64] = "";
    bool ok = features.allocate();
    if (!ok) snprintf(error, sizeof(error), "Insufficient PSRAM for airport cache");
    if (ok) ok = readCache(key, features, &range, error, sizeof(error));
    if (ok) {
      ok = detail::ensureCoverage(
          range, key.range,
          [&](bool runways, int previous_range) {
            return runways ? fetchRunways(features, error, sizeof(error)) :
                fetchAirports(key, previous_range, features, error, sizeof(error));
          },
          [&] {
            detail::associateRunways(features.data, features.count);
            return writeCache(key, features, error, sizeof(error));
          });
    }
    bool cached = false;
    if (!ok && range >= 0) {
      features.count = 0;
      int cached_range = -1;
      char cache_error[64] = "";
      cached = readCache(key, features, &cached_range, cache_error, sizeof(cache_error)) &&
               cached_range >= 0;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (generation == s_generation) {
      if (ok || cached) {
        s_features.swap(features);
        s_loaded = key;
        s_has_loaded = true;
      }
      if (ok) {
        s_status = Status::kReady;
        s_error[0] = '\0';
        s_failures = 0;
      } else {
        s_status = Status::kError;
        s_last_failure_ms = millis();
        if (s_failures < 3) ++s_failures;
        strlcpy(s_error, error, sizeof(s_error));
      }
    } else {
      xTaskNotifyGive(s_task);
    }
    xSemaphoreGive(s_mutex);
  }
}

}  // namespace

void init() {
  s_mutex = xSemaphoreCreateMutex();
  if (s_mutex == nullptr) return;
  xTaskCreatePinnedToCore(worker, "nearbyAirports", 12288, nullptr, 1, &s_task, 0);
}

void tick() {
  if (!ui::radar::showRunways() || location::displayOverrideActive() ||
      s_mutex == nullptr || s_task == nullptr) return;
  const Key key{static_cast<int32_t>(lround(location::lat() * 1e6)),
                static_cast<int32_t>(lround(location::lon() * 1e6)),
                ui::radar::rangeIndex()};
  xSemaphoreTake(s_mutex, portMAX_DELAY);
  const bool changed = !s_has_desired || !sameCenter(key, s_desired) ||
                       key.range != s_desired.range;
  const bool retry = s_status == Status::kError &&
                     millis() - s_last_failure_ms >= detail::retryDelayMs(s_failures);
  if (changed || retry) {
    if (changed) s_failures = 0;
    s_desired = key;
    s_has_desired = true;
    s_status = Status::kPending;
    ++s_generation;
    xTaskNotifyGive(s_task);
  }
  xSemaphoreGive(s_mutex);
}

Snapshot status() {
  Snapshot result{};
  if (!ui::radar::showRunways()) {
    result.status = Status::kDisabled;
  } else if (s_mutex == nullptr || s_task == nullptr) {
    result.status = Status::kError;
    strlcpy(result.error, "Airport worker unavailable", sizeof(result.error));
  } else {
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    result.status = s_status;
    strlcpy(result.error, s_error, sizeof(result.error));
    if (s_has_loaded && s_has_desired && sameCenter(s_loaded, s_desired)) {
      for (size_t i = 0; i < s_features.count; ++i) {
        if (s_features.data[i].runway) ++result.runways;
        else ++result.airports;
      }
    }
    xSemaphoreGive(s_mutex);
  }
  return result;
}

void visit(Visitor visitor, void* context) {
  if (visitor == nullptr || s_mutex == nullptr || !ui::radar::showRunways() ||
      location::displayOverrideActive()) return;
  xSemaphoreTake(s_mutex, portMAX_DELAY);
  const Key current{static_cast<int32_t>(lround(location::lat() * 1e6)),
                    static_cast<int32_t>(lround(location::lon() * 1e6)), 0};
  if (s_has_loaded && s_has_desired && sameCenter(s_loaded, s_desired) &&
      sameCenter(s_loaded, current)) {
    for (size_t i = 0; i < s_features.count; ++i) visitor(s_features.data[i], context);
  }
  xSemaphoreGive(s_mutex);
}

}  // namespace services::nearby_airports
