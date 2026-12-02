#include "services/adsb_client.h"

#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <Stream.h>
#include <Preferences.h>
#include <LittleFS.h>

#if defined(ESP32)
#include <esp_heap_caps.h>
#endif

#include <ArduinoJson.h>

#include <cstring>
#include <ctime>
#include <cmath>
#include <cctype>
#include <vector>

#include "config.h"
#include "data/large_airports.h"
#include "services/flight_history.h"
#include "services/persistent_storage.h"
#include "services/time_sync.h"
#include "ui/radar_range.h"
#include "services/radar_location.h"

#if defined(ESP32)
#include <freertos/FreeRTOS.h>
#include <freertos/portmacro.h>
#endif

namespace services::adsb {

#define LittleFS services::persistentStorage()

namespace {

constexpr char kApiBase[] = "https://opendata.adsb.fi/api/v3/lat/";
constexpr float kKmPerNm = 1.852f;

// AirLabs flight endpoint for departure/destination lookup by callsign.
constexpr char kAirlabsFlightApiBase[] = "https://airlabs.co/api/v9/flight";
constexpr unsigned long kRouteCacheTtlMs = 30UL * 60UL * 1000UL;  // 30 minutes for confirmed/invalid routes
constexpr unsigned long kRouteErrorCacheTtlMs = 30UL * 1000UL;  // 30 sec for transient errors / 404s
constexpr unsigned long kRouteUnknownCacheTtlMs = 30UL * 60UL * 1000UL;  // 30 min for ambiguous/distance-rejected routes
constexpr unsigned long kRouteLookupThrottleMs = 10UL * 1000UL;  // 10 sec between lookups (global gate)
constexpr unsigned long kRouteQuotaExceededTtlMs = 60UL * 60UL * 1000UL;  // 60 min when monthly quota is exhausted
constexpr size_t kRouteCacheSize = 64;
constexpr char kAdsbPrefsNamespace[] = "adsb";
constexpr char kAirlabsApiKeyPref[] = "airlabsKey";
constexpr char kAirlabsMonthPref[] = "airMon";
constexpr char kAirlabsCountPref[] = "airCnt";
constexpr char kRouteCacheBackupPref[] = "routebak";
constexpr size_t kAirlabsApiKeyMaxLen = 96;
constexpr uint32_t kAirlabsMonthlyLimit = 1000;
constexpr char kRoutePersistentPath[] = "/route_dd_cache.csv";
constexpr uint32_t kRoutePersistentRetentionSec = 30UL * 24UL * 60UL * 60UL;
constexpr size_t kRoutePersistentMaxEntries = 400;
constexpr size_t kRoutePersistentRewriteEveryWrites = 64;

unsigned long s_last_route_lookup_ms = 0;  // Throttle to avoid screen freeze at startup
// Use conservative TLS timing/retry values; ESP32-C3 handshakes can be bursty
// right after reconnect and need a bit more headroom.
constexpr int kConnectAttemptMs = 900;
constexpr unsigned long kRequestTimeoutMs = 1500;
constexpr uint8_t kRequestRetryCount = 1;
constexpr unsigned long kRetryDelayMs = 500;
constexpr int kTlsHandshakeTimeoutSec = 5;  // Increased from 2 to 5 seconds
// ADSB.fi redirects HTTP→HTTPS; use TLS but with reduced heap thresholds.
// setInsecure() + identity encoding should minimize memory footprint.
constexpr uint32_t kMinHeapForTlsBytes = 28000;  // Reduced: setInsecure() is lightweight
constexpr uint32_t kMinLargestBlockForTlsBytes = 20000;  // Reduced threshold

struct RouteCacheEntry {
  char hex[7];
  char callsign[10];  // Include callsign to handle aircraft changing flights
  char dep[5];
  char dest[5];
  unsigned long expires_ms;
  bool valid;
  RouteQuality quality;
};
RouteCacheEntry s_route_cache[kRouteCacheSize];

struct PersistedRouteEntry {
  char callsign[10];
  char dep[5];
  char dest[5];
  uint32_t updated_unix;
  bool valid;
};

PersistedRouteEntry s_persisted_routes[kRoutePersistentMaxEntries];
bool s_persisted_routes_loaded = false;
size_t s_persisted_route_write_count = 0;

// New routes are queued in RAM and appended in batches: each flash write
// stalls the SPI bus shared with PSRAM and makes the RGB LCD jitter.
constexpr size_t kMaxPendingRouteLines = 16;
constexpr unsigned long kRouteFlushIntervalMs = 60UL * 1000UL;
char s_pending_route_lines[kMaxPendingRouteLines][40];
size_t s_pending_route_count = 0;
unsigned long s_last_route_flush_ms = 0;
char s_airlabs_api_key[kAirlabsApiKeyMaxLen + 1] = "";
bool s_airlabs_key_loaded = false;
bool s_airlabs_quota_loaded = false;
uint32_t s_airlabs_month = 0;
uint32_t s_airlabs_count = 0;

void savePersistentRoute(const char* callsign, const char* dep, const char* dest,
                         uint32_t updated_unix = 0);
bool checkPersistentRouteCache(const Aircraft& ac, char* dep_out, size_t dep_len,
                               char* dest_out, size_t dest_len,
                               RouteQuality* quality_out);

void loadAirlabsApiKeyIfNeeded() {
  if (s_airlabs_key_loaded) {
    return;
  }
  s_airlabs_key_loaded = true;
  s_airlabs_api_key[0] = '\0';

  Preferences prefs;
  if (!prefs.begin(kAdsbPrefsNamespace, true)) {
    return;
  }
  const String saved = prefs.getString(kAirlabsApiKeyPref, "");
  prefs.end();

  if (saved.length() == 0) {
    return;
  }

  strlcpy(s_airlabs_api_key, saved.c_str(), sizeof(s_airlabs_api_key));
}

bool sanitizeAirlabsApiKey(const char* in, char* out, size_t out_len) {
  if (out == nullptr || out_len == 0) {
    return false;
  }
  out[0] = '\0';
  if (in == nullptr) {
    return true;
  }

  while (*in != '\0' && std::isspace(static_cast<unsigned char>(*in))) {
    ++in;
  }

  const char* end = in + strlen(in);
  while (end > in && std::isspace(static_cast<unsigned char>(*(end - 1)))) {
    --end;
  }

  const size_t len = static_cast<size_t>(end - in);
  if (len == 0) {
    return true;
  }
  if (len > kAirlabsApiKeyMaxLen || len >= out_len) {
    return false;
  }

  for (size_t i = 0; i < len; ++i) {
    const char c = in[i];
    if (c < 33 || c > 126) {
      return false;
    }
  }

  memcpy(out, in, len);
  out[len] = '\0';
  return true;
}

uint32_t currentUtcYearMonth() {
  uint32_t unix_now = static_cast<uint32_t>(timeSync_getUnixTime());
  if (unix_now == 0) {
    unix_now = static_cast<uint32_t>(time(nullptr));
  }
  if (unix_now == 0) {
    return 0;
  }

  time_t t = static_cast<time_t>(unix_now);
  struct tm tm_utc {};
  gmtime_r(&t, &tm_utc);
  return static_cast<uint32_t>((tm_utc.tm_year + 1900) * 100 + (tm_utc.tm_mon + 1));
}

void loadAirlabsQuotaIfNeeded() {
  if (s_airlabs_quota_loaded) {
    return;
  }
  s_airlabs_quota_loaded = true;

  Preferences prefs;
  if (!prefs.begin(kAdsbPrefsNamespace, true)) {
    return;
  }
  s_airlabs_month = prefs.getUInt(kAirlabsMonthPref, 0);
  s_airlabs_count = prefs.getUInt(kAirlabsCountPref, 0);
  prefs.end();
}

void saveAirlabsQuota() {
  Preferences prefs;
  if (!prefs.begin(kAdsbPrefsNamespace, false)) {
    return;
  }
  prefs.putUInt(kAirlabsMonthPref, s_airlabs_month);
  prefs.putUInt(kAirlabsCountPref, s_airlabs_count);
  prefs.end();
}

bool reserveAirlabsBudget() {
  loadAirlabsQuotaIfNeeded();

  const uint32_t ym = currentUtcYearMonth();
  if (ym != 0 && s_airlabs_month != ym) {
    s_airlabs_month = ym;
    s_airlabs_count = 0;
  }

  if (s_airlabs_count >= kAirlabsMonthlyLimit) {
    return false;
  }

  ++s_airlabs_count;
  saveAirlabsQuota();
  return true;
}

bool normalizeFlightCallsign(const char* in, char* out, size_t out_len) {
  if (in == nullptr || out == nullptr || out_len == 0) {
    return false;
  }
  out[0] = '\0';

  size_t pos = 0;
  for (const char* p = in; *p != '\0'; ++p) {
    const unsigned char c = static_cast<unsigned char>(*p);
    if (std::isspace(c)) {
      continue;
    }
    if (pos + 1 >= out_len) {
      return false;
    }
    out[pos++] = static_cast<char>(std::toupper(c));
  }
  out[pos] = '\0';
  return pos >= 3;
}

bool parseIcaoCode(const char* raw, char* out, size_t out_len) {
  if (raw == nullptr || out == nullptr || out_len < 5) {
    return false;
  }
  const size_t n = strlen(raw);
  if (n != 4) {
    return false;
  }
  for (size_t i = 0; i < 4; ++i) {
    const unsigned char c = static_cast<unsigned char>(raw[i]);
    if (!std::isalpha(c)) {
      return false;
    }
    out[i] = static_cast<char>(std::toupper(c));
  }
  out[4] = '\0';
  return true;
}

bool routeFromAirlabsResponse(const JsonVariantConst& route_obj,
                              char* dep_out, size_t dep_len,
                              char* dest_out, size_t dest_len) {
  if (!route_obj.is<JsonObjectConst>()) {
    return false;
  }

  const JsonObjectConst obj = route_obj.as<JsonObjectConst>();
  const char* dep = obj["dep_icao"] | "";
  if (dep[0] == '\0') dep = obj["departure_icao"] | "";
  if (dep[0] == '\0') dep = obj["origin_icao"] | "";
  if (dep[0] == '\0') dep = obj["from_icao"] | "";

  const char* dest = obj["arr_icao"] | "";
  if (dest[0] == '\0') dest = obj["arrival_icao"] | "";
  if (dest[0] == '\0') dest = obj["destination_icao"] | "";
  if (dest[0] == '\0') dest = obj["to_icao"] | "";

  char dep_icao[5];
  char dest_icao[5];
  if (!parseIcaoCode(dep, dep_icao, sizeof(dep_icao)) ||
      !parseIcaoCode(dest, dest_icao, sizeof(dest_icao))) {
    return false;
  }

  strlcpy(dep_out, dep_icao, dep_len);
  strlcpy(dest_out, dest_icao, dest_len);
  return true;
}

Aircraft s_aircraft[kMaxAircraft];
size_t s_aircraft_count = 0;
PollFn s_poll_fn = nullptr;
unsigned long s_next_fetch_allowed_ms = 0;
uint8_t s_consecutive_fetch_failures = 0;
uint64_t s_total_payload_bytes = 0;
uint32_t s_payload_buckets[60] = {0};
uint32_t s_payload_minute_cursor = 0;
bool s_payload_buckets_initialized = false;

// Stats tracking
uint32_t s_total_http_requests = 0;
uint32_t s_successful_http_responses = 0;
uint32_t s_successful_empty_responses = 0;
uint32_t s_consecutive_empty_responses = 0;
uint32_t s_http_errors = 0;
uint32_t s_protocol_errors = 0;
uint32_t s_json_parse_errors = 0;
uint32_t s_last_aircraft_count = 0;
uint64_t s_total_aircraft_tracked_since_boot = 0;
std::vector<uint32_t> s_seen_aircraft_ids;
uint64_t s_boot_time_ms = 0;
uint64_t s_last_nonempty_response_ms = 0;
int32_t s_last_http_code = 0;
char s_last_status_message[32] = "";

#if defined(ESP32)
portMUX_TYPE s_aircraft_mux = portMUX_INITIALIZER_UNLOCKED;
#endif

bool parseAircraftHex(const char* hex, uint32_t* aircraft_id) {
  if (hex == nullptr || aircraft_id == nullptr || strlen(hex) != 6) {
    return false;
  }

  uint32_t value = 0;
  for (size_t i = 0; i < 6; ++i) {
    const char c = hex[i];
    uint8_t digit = 0;
    if (c >= '0' && c <= '9') {
      digit = static_cast<uint8_t>(c - '0');
    } else if (c >= 'a' && c <= 'f') {
      digit = static_cast<uint8_t>(c - 'a' + 10);
    } else if (c >= 'A' && c <= 'F') {
      digit = static_cast<uint8_t>(c - 'A' + 10);
    } else {
      return false;
    }
    value = (value << 4) | digit;
  }

  *aircraft_id = value;
  return true;
}

void recordUniqueAircraftSeen(const char* hex) {
  uint32_t aircraft_id = 0;
  if (!parseAircraftHex(hex, &aircraft_id)) {
    return;
  }

  for (const uint32_t seen_id : s_seen_aircraft_ids) {
    if (seen_id == aircraft_id) {
      return;
    }
  }

  s_seen_aircraft_ids.push_back(aircraft_id);
  ++s_total_aircraft_tracked_since_boot;
}

void advancePayloadBuckets(uint32_t now_minute) {
  if (!s_payload_buckets_initialized) {
    s_payload_buckets_initialized = true;
    s_payload_minute_cursor = now_minute;
    return;
  }

  if (now_minute == s_payload_minute_cursor) {
    return;
  }

  uint32_t delta = now_minute - s_payload_minute_cursor;
  if (delta >= 60) {
    for (size_t i = 0; i < 60; ++i) {
      s_payload_buckets[i] = 0;
    }
    s_payload_minute_cursor = now_minute;
    return;
  }

  while (delta-- > 0) {
    ++s_payload_minute_cursor;
    s_payload_buckets[s_payload_minute_cursor % 60] = 0;
  }
}

void recordPayloadBytes(uint32_t bytes) {
  const uint32_t now_minute = millis() / 60000UL;
  advancePayloadBuckets(now_minute);
  s_payload_buckets[now_minute % 60] += bytes;
  s_total_payload_bytes += bytes;
}

uint32_t rollingPayloadBytesLastHour() {
  const uint32_t now_minute = millis() / 60000UL;
  advancePayloadBuckets(now_minute);
  uint32_t sum = 0;
  for (size_t i = 0; i < 60; ++i) {
    sum += s_payload_buckets[i];
  }
  return sum;
}

void pollNetwork() {
  if (s_poll_fn != nullptr) {
    s_poll_fn();
  }
}

void registerFetchFailure() {
  if (s_consecutive_fetch_failures < 6) {
    ++s_consecutive_fetch_failures;
  }
  unsigned long backoff_ms = 1000UL << s_consecutive_fetch_failures;
  if (backoff_ms > 30000UL) {
    backoff_ms = 30000UL;
  }
  s_next_fetch_allowed_ms = millis() + backoff_ms;
}

void registerFetchSuccess() {
  s_consecutive_fetch_failures = 0;
  s_next_fetch_allowed_ms = 0;
}

void printPayloadPreview(const String& payload) {
  const size_t max_preview = 160;
  const size_t n = payload.length() < max_preview ? payload.length() : max_preview;
  String preview = payload.substring(0, n);
  preview.replace('\n', ' ');
  preview.replace('\r', ' ');
  PR_SERIAL.printf("adsb: payload preview (%u bytes): %s\n",
                static_cast<unsigned>(n), preview.c_str());
}

float kmToNauticalMiles(float km) { return km / kKmPerNm; }

float normalizeAngleDeg(float deg) {
  while (deg < 0.0f) {
    deg += 360.0f;
  }
  while (deg >= 360.0f) {
    deg -= 360.0f;
  }
  return deg;
}

float angleDiffDeg(float a, float b) {
  float diff = normalizeAngleDeg(a) - normalizeAngleDeg(b);
  while (diff < -180.0f) {
    diff += 360.0f;
  }
  while (diff > 180.0f) {
    diff -= 360.0f;
  }
  return std::fabs(diff);
}

double bearingDeg(double lat1_deg, double lon1_deg, double lat2_deg, double lon2_deg) {
  constexpr double kPi = 3.14159265358979323846;
  constexpr double kDegToRad = kPi / 180.0;
  constexpr double kRadToDeg = 180.0 / kPi;
  const double lat1 = lat1_deg * kDegToRad;
  const double lat2 = lat2_deg * kDegToRad;
  const double dlon = (lon2_deg - lon1_deg) * kDegToRad;
  const double y = std::sin(dlon) * std::cos(lat2);
  const double x = std::cos(lat1) * std::sin(lat2) -
                   std::sin(lat1) * std::cos(lat2) * std::cos(dlon);
  return normalizeAngleDeg(static_cast<float>(std::atan2(y, x) * kRadToDeg));
}

// Haversine distance between two points on Earth in kilometers
double haversineKm(double lat1_deg, double lon1_deg, double lat2_deg, double lon2_deg) {
  constexpr double kPi = 3.14159265358979323846;
  constexpr double kDegToRad = kPi / 180.0;
  constexpr double kEarthRadiusKm = 6371.0;
  
  const double lat1 = lat1_deg * kDegToRad;
  const double lat2 = lat2_deg * kDegToRad;
  const double dlat = (lat2_deg - lat1_deg) * kDegToRad;
  const double dlon = (lon2_deg - lon1_deg) * kDegToRad;
  
  const double sin_dlat_2 = std::sin(dlat / 2.0);
  const double sin_dlon_2 = std::sin(dlon / 2.0);
  const double a = sin_dlat_2 * sin_dlat_2 + 
                   std::cos(lat1) * std::cos(lat2) * sin_dlon_2 * sin_dlon_2;
  const double c = 2.0 * std::asin(std::sqrt(a));
  return kEarthRadiusKm * c;
}

bool lookupAirportCoords(const char* icao, double* lat_deg, double* lon_deg) {
  if (icao == nullptr || icao[0] == '\0' || lat_deg == nullptr || lon_deg == nullptr) {
    return false;
  }

  for (size_t i = 0; i < data::large_airports::kAirportCount; ++i) {
    if (strcmp(data::large_airports::kAirports[i].ident, icao) == 0) {
      *lat_deg = static_cast<double>(data::large_airports::kAirports[i].lat_e7) / 1e7;
      *lon_deg = static_cast<double>(data::large_airports::kAirports[i].lon_e7) / 1e7;
      return true;
    }
  }

  return false;
}

RouteQuality validateRouteDirection(const Aircraft& ac, const char* dep, const char* dest) {
  if (strcmp(ac.squawk, "1200") == 0) {
    return RouteQuality::kUnknown;
  }
  if (!ac.track_valid) {
    return RouteQuality::kUnknown;
  }
  if (ac.gs_knots < 100.0f) {
    return RouteQuality::kUnknown;
  }
  if (dep == nullptr || dest == nullptr || dep[0] == '\0' || dest[0] == '\0') {
    return RouteQuality::kUnknown;
  }

  double dep_lat = 0.0;
  double dep_lon = 0.0;
  double dest_lat = 0.0;
  double dest_lon = 0.0;
  if (!lookupAirportCoords(dep, &dep_lat, &dep_lon) ||
      !lookupAirportCoords(dest, &dest_lat, &dest_lon)) {
    return RouteQuality::kUnknown;
  }

  // Sanity check: great circle path between dep/dest must pass within 100nm of configured location
  constexpr float kMaxRouteDistanceNm = 100.0f;
  double my_lat = 0.0;
  double my_lon = 0.0;
  services::location::displayPosition(&my_lat, &my_lon);
  
  // Calculate cross-track distance: minimum distance from my location to the great circle arc
  const double dep_to_dest_dist = haversineKm(dep_lat, dep_lon, dest_lat, dest_lon);
  const double dep_to_me_dist = haversineKm(dep_lat, dep_lon, my_lat, my_lon);
  const double dest_to_me_dist = haversineKm(dest_lat, dest_lon, my_lat, my_lon);
  
  // Simple approximation: check if I'm reasonably close to the route at either endpoint
  // A more exact cross-track calculation would be complex; this is good enough for sanity check
  const float dep_to_dest_nm = kmToNauticalMiles(dep_to_dest_dist);
  const float dep_to_me_nm = kmToNauticalMiles(dep_to_me_dist);
  const float dest_to_me_nm = kmToNauticalMiles(dest_to_me_dist);
  
  // If both endpoints are within 100nm, or the route reasonably approaches us, keep it
  const bool dep_close = dep_to_me_nm <= kMaxRouteDistanceNm;
  const bool dest_close = dest_to_me_nm <= kMaxRouteDistanceNm;
  const bool route_long = dep_to_dest_nm > kMaxRouteDistanceNm * 2.0f;  // Long route might pass near us
  
  // Reject if both airports are far away AND the route is relatively short (doesn't pass through us)
  if (!dep_close && !dest_close && !route_long) {
    return RouteQuality::kDistanceRejected;
  }

  const float route_bearing = static_cast<float>(bearingDeg(dep_lat, dep_lon, dest_lat, dest_lon));
  const float track_bearing = normalizeAngleDeg(ac.track_deg);
  const float diff = angleDiffDeg(route_bearing, track_bearing);

  constexpr float kConfirmedToleranceDeg = 80.0f;
  constexpr float kInvalidToleranceDeg = 120.0f;

  if (diff <= kConfirmedToleranceDeg) {
    return RouteQuality::kConfirmed;
  }
  if (diff >= kInvalidToleranceDeg) {
    return RouteQuality::kInvalid;
  }
  return RouteQuality::kUnknown;
}

void copyAircraftIntoShared(const Aircraft* src, size_t count) {
#if defined(ESP32)
  portENTER_CRITICAL(&s_aircraft_mux);
#endif
  const size_t capped_count = (count > kMaxAircraft) ? kMaxAircraft : count;
  for (size_t i = 0; i < capped_count; ++i) {
    s_aircraft[i] = src[i];
  }
  s_aircraft_count = capped_count;
#if defined(ESP32)
  portEXIT_CRITICAL(&s_aircraft_mux);
#endif
}

void cacheRoute(const char* hex, const char* callsign, const char* dep, const char* dest,
                RouteQuality quality, unsigned long ttl_ms) {
  size_t slot = 0;
  unsigned long oldest = ULONG_MAX;
  for (size_t i = 0; i < kRouteCacheSize; ++i) {
    if (!s_route_cache[i].valid) {
      slot = i;
      break;
    }
    if (s_route_cache[i].expires_ms < oldest) {
      oldest = s_route_cache[i].expires_ms;
      slot = i;
    }
  }
  strlcpy(s_route_cache[slot].hex, hex, sizeof(s_route_cache[slot].hex));
  strlcpy(s_route_cache[slot].callsign, callsign, sizeof(s_route_cache[slot].callsign));
  strlcpy(s_route_cache[slot].dep, dep ? dep : "", sizeof(s_route_cache[slot].dep));
  strlcpy(s_route_cache[slot].dest, dest ? dest : "", sizeof(s_route_cache[slot].dest));
  s_route_cache[slot].expires_ms = millis() + ttl_ms;
  s_route_cache[slot].valid = true;
  s_route_cache[slot].quality = quality;
}

bool readJsonFloat(const JsonObject& obj, const char* key, float* out) {
  if (obj[key].is<float>() || obj[key].is<double>() || obj[key].is<int>()) {
    *out = obj[key].as<float>();
    return true;
  }
  return false;
}

int32_t pickVerticalRateFpm(const JsonObject& plane) {
  float v = 0.0f;
  if (readJsonFloat(plane, "baro_rate", &v) ||
      readJsonFloat(plane, "geom_rate", &v) ||
      readJsonFloat(plane, "vert_rate", &v) ||
      readJsonFloat(plane, "roc", &v)) {
    return static_cast<int32_t>(lroundf(v));
  }
  return kInvalidVerticalRateFpm;
}

float pickNoseHeading(const JsonObject& plane) {
  float v = 0.0f;
  if (readJsonFloat(plane, "true_heading", &v)) {
    return v;
  }
  if (readJsonFloat(plane, "mag_heading", &v)) {
    return v;
  }
  if (readJsonFloat(plane, "track", &v)) {
    return v;
  }
  if (readJsonFloat(plane, "dir", &v)) {
    return v;
  }
  return 0.0f;
}

bool pickTrackHeading(const JsonObject& plane, float* out) {
  if (out == nullptr) {
    return false;
  }
  float v = 0.0f;
  if (readJsonFloat(plane, "track", &v)) {
    *out = v;
    return true;
  }
  if (readJsonFloat(plane, "true_heading", &v)) {
    *out = v;
    return true;
  }
  if (readJsonFloat(plane, "mag_heading", &v)) {
    *out = v;
    return true;
  }
  if (readJsonFloat(plane, "dir", &v)) {
    *out = v;
    return true;
  }
  *out = 0.0f;
  return false;
}

float pickGroundSpeed(const JsonObject& plane) {
  float v = 0.0f;
  if (readJsonFloat(plane, "gs", &v)) {
    return v;
  }
  if (readJsonFloat(plane, "tas", &v)) {
    return v;
  }
  if (readJsonFloat(plane, "ias", &v)) {
    return v;
  }
  return 0.0f;
}

bool isOnGround(const JsonObject& plane) {
  if (!plane["alt_baro"].is<const char*>()) {
    return false;
  }
  return strcmp(plane["alt_baro"].as<const char*>(), "ground") == 0;
}

int32_t pickAltitudeFeet(const JsonObject& plane) {
  if (isOnGround(plane)) {
    return -1;
  }

  float alt = 0.0f;
  if (readJsonFloat(plane, "alt_baro", &alt) ||
      readJsonFloat(plane, "alt_geom", &alt)) {
    return static_cast<int32_t>(lroundf(alt));
  }
  return -1;
}

void copyJsonStringTrimmed(const JsonObject& obj, const char* key, char* out,
                           size_t out_len) {
  out[0] = '\0';
  if (out_len == 0 || !obj[key].is<const char*>()) {
    return;
  }
  const char* s = obj[key].as<const char*>();
  size_t n = strnlen(s, out_len - 1);
  while (n > 0 && s[n - 1] == ' ') {
    --n;
  }
  memcpy(out, s, n);
  out[n] = '\0';
}

void copyJsonStringOrNumber(const JsonObject& obj, const char* key, char* out,
                            size_t out_len) {
  out[0] = '\0';
  if (out_len == 0) {
    return;
  }

  if (obj[key].is<const char*>()) {
    copyJsonStringTrimmed(obj, key, out, out_len);
    return;
  }
  if (obj[key].is<int>() || obj[key].is<long>() || obj[key].is<unsigned int>() ||
      obj[key].is<unsigned long>()) {
    snprintf(out, out_len, "%ld", static_cast<long>(obj[key].as<long>()));
  }
}

void formatAltitudeTag(int32_t alt_ft, int32_t vert_rate_fpm,
                       char* out, size_t out_len) {
  out[0] = '\0';
  if (out_len == 0) {
    return;
  }

  if (alt_ft < 0) {
    strncpy(out, "GND", out_len - 1);
    out[out_len - 1] = '\0';
    return;
  }

  const char* pointer = "";
  if (vert_rate_fpm > 0) {
    pointer = " ^";
  } else if (vert_rate_fpm < 0) {
    pointer = " v";
  }
  snprintf(out, out_len, "%ld ft%s", static_cast<long>(alt_ft), pointer);
}

void fillTagFields(Aircraft* ac, const JsonObject& plane) {
  copyJsonStringTrimmed(plane, "flight", ac->callsign, sizeof(ac->callsign));
  if (ac->callsign[0] == '\0') {
    copyJsonStringTrimmed(plane, "hex", ac->callsign, sizeof(ac->callsign));
  }

  ac->alt_ft = pickAltitudeFeet(plane);
  ac->vert_rate_fpm = pickVerticalRateFpm(plane);
  copyJsonStringTrimmed(plane, "t", ac->type, sizeof(ac->type));
  formatAltitudeTag(ac->alt_ft, ac->vert_rate_fpm, ac->alt, sizeof(ac->alt));
  copyJsonStringOrNumber(plane, "squawk", ac->squawk, sizeof(ac->squawk));
  copyJsonStringOrNumber(plane, "category", ac->category, sizeof(ac->category));
}

// Lookup d/d route via AirLabs using the aircraft callsign.
// Results are cached by hex+callsign.
RouteQuality lookupAirlabsRoute(const Aircraft& ac,
                                char* dep_out, size_t dep_len,
                                char* dest_out, size_t dest_len) {
  dep_out[0] = '\0';
  dest_out[0] = '\0';

  if (ac.callsign[0] == '\0' || ac.hex[0] == '\0') return RouteQuality::kUnknown;
  if (strcmp(ac.squawk, "1200") == 0) return RouteQuality::kUnknown;
  if (WiFi.status() != WL_CONNECTED) return RouteQuality::kUnknown;
  if (ESP.getFreeHeap() < kMinHeapForTlsBytes) return RouteQuality::kUnknown;

  loadAirlabsApiKeyIfNeeded();
  if (s_airlabs_api_key[0] == '\0') {
    return RouteQuality::kUnknown;
  }

  char flight_icao[16];
  if (!normalizeFlightCallsign(ac.callsign, flight_icao, sizeof(flight_icao))) {
    return RouteQuality::kUnknown;
  }

  if (!reserveAirlabsBudget()) {
    PR_SERIAL.printf("adsb: airlabs budget exhausted this month (%lu)\n",
                     static_cast<unsigned long>(kAirlabsMonthlyLimit));
    cacheRoute(ac.hex, ac.callsign, "", "", RouteQuality::kError, kRouteQuotaExceededTtlMs);
    return RouteQuality::kError;
  }

  String url = kAirlabsFlightApiBase;
  url += "?flight_icao=";
  url += flight_icao;
  url += "&api_key=";
  url += s_airlabs_api_key;

  services::PersistentStorageLock lock;
  WiFiClientSecure client;
  client.setInsecure();
  client.setTimeout(kRequestTimeoutMs);
  client.setHandshakeTimeout(kTlsHandshakeTimeoutSec);

  HTTPClient http;
  if (!http.begin(client, url)) return RouteQuality::kUnknown;
  http.addHeader("Accept", "application/json");
  http.setUserAgent("ESP32-Plane-Radar/1.0");
  http.setReuse(false);
  http.setConnectTimeout(kConnectAttemptMs);
  http.setTimeout(kRequestTimeoutMs);

  PR_SERIAL.printf("adsb: airlabs [%s/%s] querying...\n", ac.callsign, ac.hex);
  const int code = http.GET();
  if (code == 404) {
    http.end();
    cacheRoute(ac.hex, ac.callsign, "", "", RouteQuality::kNotFound, kRouteErrorCacheTtlMs);
    return RouteQuality::kNotFound;
  }
  if (code == 429) {
    http.end();
    PR_SERIAL.printf("adsb: airlabs [%s] quota HTTP %d\n", ac.callsign, code);
    cacheRoute(ac.hex, ac.callsign, "", "", RouteQuality::kError, kRouteQuotaExceededTtlMs);
    return RouteQuality::kError;
  }
  if (code != HTTP_CODE_OK) {
    http.end();
    PR_SERIAL.printf("adsb: airlabs [%s] HTTP %d\n", ac.callsign, code);
    cacheRoute(ac.hex, ac.callsign, "", "", RouteQuality::kError, kRouteErrorCacheTtlMs);
    return RouteQuality::kError;
  }

  JsonDocument doc;
  const DeserializationError err = deserializeJson(doc, *http.getStreamPtr());
  http.end();

  if (err) {
    PR_SERIAL.printf("adsb: airlabs [%s] JSON error: %s\n", ac.callsign, err.c_str());
    cacheRoute(ac.hex, ac.callsign, "", "", RouteQuality::kError, kRouteErrorCacheTtlMs);
    return RouteQuality::kError;
  }

  bool extracted = false;
  JsonVariantConst response = doc["response"];
  if (response.is<JsonArrayConst>()) {
    JsonArrayConst arr = response.as<JsonArrayConst>();
    if (!arr.isNull() && arr.size() > 0) {
      extracted = routeFromAirlabsResponse(arr[0], dep_out, dep_len, dest_out, dest_len);
    }
  } else {
    extracted = routeFromAirlabsResponse(response, dep_out, dep_len, dest_out, dest_len);
  }

  if (!extracted) {
    PR_SERIAL.printf("adsb: airlabs [%s] missing usable dep/dest ICAO\n", ac.callsign);
    cacheRoute(ac.hex, ac.callsign, "", "", RouteQuality::kNotFound, kRouteErrorCacheTtlMs);
    return RouteQuality::kNotFound;
  }

  const RouteQuality quality = validateRouteDirection(ac, dep_out, dest_out);
  if (quality == RouteQuality::kConfirmed) {
    PR_SERIAL.printf("adsb: airlabs [%s] parsed route: %s->%s\n", ac.callsign, dep_out, dest_out);
    cacheRoute(ac.hex, ac.callsign, dep_out, dest_out, quality, kRouteCacheTtlMs);
    savePersistentRoute(ac.callsign, dep_out, dest_out);
    return quality;
  }

  if (quality == RouteQuality::kInvalid) {
    PR_SERIAL.printf("adsb: airlabs [%s] invalid route direction: %s->%s (track=%.0f)\n",
                  ac.callsign, dep_out, dest_out, ac.track_deg);
    cacheRoute(ac.hex, ac.callsign, dep_out, dest_out, quality, kRouteCacheTtlMs);
    savePersistentRoute(ac.callsign, dep_out, dest_out);
    return quality;
  }

  cacheRoute(ac.hex, ac.callsign, "", "", RouteQuality::kUnknown, kRouteUnknownCacheTtlMs);
  return RouteQuality::kUnknown;
}

// Cache-only lookup — no network, instant.
// Returns true if the cache has a non-expired entry for this hex+callsign (positive or negative).
// dep_out/dest_out are populated only for positive entries; empty strings for negative.
bool checkRouteCache(const char* hex, const char* callsign, char* dep_out, size_t dep_len,
                     char* dest_out, size_t dest_len, RouteQuality* quality_out) {
  dep_out[0] = '\0';
  dest_out[0] = '\0';
  for (size_t i = 0; i < kRouteCacheSize; ++i) {
    if (s_route_cache[i].valid && strcmp(s_route_cache[i].hex, hex) == 0 &&
        strcmp(s_route_cache[i].callsign, callsign) == 0) {
      if (static_cast<long>(millis() - s_route_cache[i].expires_ms) < 0) {
        if (quality_out != nullptr) {
          *quality_out = s_route_cache[i].quality;
        }
        if (s_route_cache[i].quality == RouteQuality::kConfirmed ||
            s_route_cache[i].quality == RouteQuality::kInvalid) {
          strlcpy(dep_out, s_route_cache[i].dep, dep_len);
          strlcpy(dest_out, s_route_cache[i].dest, dest_len);
        }
        return true;  // Cache hit (positive or negative — don't query again)
      }
      s_route_cache[i].valid = false;
      break;
    }
  }
  return false;
}

int findPersistedRouteSlot(const char* callsign) {
  if (callsign == nullptr || callsign[0] == '\0') {
    return -1;
  }
  for (size_t i = 0; i < kRoutePersistentMaxEntries; ++i) {
    if (s_persisted_routes[i].valid && strcmp(s_persisted_routes[i].callsign, callsign) == 0) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

size_t pickPersistedRouteSlotForInsert() {
  size_t oldest_slot = 0;
  uint32_t oldest_unix = UINT32_MAX;
  for (size_t i = 0; i < kRoutePersistentMaxEntries; ++i) {
    if (!s_persisted_routes[i].valid) {
      return i;
    }
    if (s_persisted_routes[i].updated_unix < oldest_unix) {
      oldest_unix = s_persisted_routes[i].updated_unix;
      oldest_slot = i;
    }
  }
  return oldest_slot;
}

void rewritePersistentRouteCacheFile() {
  services::PersistentStorageLock lock;
  if (!LittleFS.begin(false)) {
    return;
  }
  File f = LittleFS.open(kRoutePersistentPath, "w");
  if (!f) {
    return;
  }
  for (size_t i = 0; i < kRoutePersistentMaxEntries; ++i) {
    if (!s_persisted_routes[i].valid) {
      continue;
    }
    f.printf("%lu,%s,%s,%s\n",
             static_cast<unsigned long>(s_persisted_routes[i].updated_unix),
             s_persisted_routes[i].callsign,
             s_persisted_routes[i].dep,
             s_persisted_routes[i].dest);
  }
  f.close();
}

void restorePersistentRouteCacheFromBackupIfPresent() {
  services::PersistentStorageLock lock;
  Preferences prefs;
  if (!prefs.begin(kAdsbPrefsNamespace, false)) {
    return;
  }

  const size_t backup_len = prefs.getBytesLength(kRouteCacheBackupPref);
  if (backup_len == 0 || backup_len > 32768) {
    prefs.end();
    return;
  }

  std::vector<uint8_t> backup(backup_len);
  const size_t got = prefs.getBytes(kRouteCacheBackupPref, backup.data(), backup_len);
  if (got != backup_len) {
    prefs.end();
    return;
  }

  File out = LittleFS.open(kRoutePersistentPath, "w");
  if (!out) {
    prefs.end();
    return;
  }

  const size_t wrote = out.write(backup.data(), backup.size());
  out.close();
  if (wrote == backup.size()) {
    prefs.remove(kRouteCacheBackupPref);
  }
  prefs.end();
}

void loadPersistentRouteCache() {
  if (s_persisted_routes_loaded) {
    return;
  }
  s_persisted_routes_loaded = true;

  for (size_t i = 0; i < kRoutePersistentMaxEntries; ++i) {
    s_persisted_routes[i] = PersistedRouteEntry{};
  }

  services::PersistentStorageLock lock;
  if (!LittleFS.begin(false)) {
    return;
  }

  if (!LittleFS.exists(kRoutePersistentPath)) {
    restorePersistentRouteCacheFromBackupIfPresent();
  }

  File f = LittleFS.open(kRoutePersistentPath, "r");
  if (!f) {
    return;
  }

  const uint32_t now_unix = static_cast<uint32_t>(timeSync_getUnixTime());
  while (f.available()) {
    String line = f.readStringUntil('\n');
    line.trim();
    if (line.length() == 0) {
      continue;
    }

    int p1 = line.indexOf(',');
    if (p1 <= 0) {
      continue;
    }
    int p2 = line.indexOf(',', p1 + 1);
    if (p2 <= p1 + 1) {
      continue;
    }
    int p3 = line.indexOf(',', p2 + 1);
    if (p3 <= p2 + 1) {
      continue;
    }

    const String unix_str = line.substring(0, p1);
    const String callsign = line.substring(p1 + 1, p2);
    const String dep = line.substring(p2 + 1, p3);
    const String dest = line.substring(p3 + 1);

    if (callsign.length() == 0 || dep.length() == 0 || dest.length() == 0) {
      continue;
    }

    const uint32_t updated_unix = static_cast<uint32_t>(strtoul(unix_str.c_str(), nullptr, 10));
    if (updated_unix == 0) {
      continue;
    }
    if (now_unix > 0 && updated_unix + kRoutePersistentRetentionSec < now_unix) {
      continue;
    }

    int slot = findPersistedRouteSlot(callsign.c_str());
    if (slot < 0) {
      slot = static_cast<int>(pickPersistedRouteSlotForInsert());
    }

    strlcpy(s_persisted_routes[slot].callsign, callsign.c_str(),
            sizeof(s_persisted_routes[slot].callsign));
    strlcpy(s_persisted_routes[slot].dep, dep.c_str(), sizeof(s_persisted_routes[slot].dep));
    strlcpy(s_persisted_routes[slot].dest, dest.c_str(), sizeof(s_persisted_routes[slot].dest));
    s_persisted_routes[slot].updated_unix = updated_unix;
    s_persisted_routes[slot].valid = true;
  }
  f.close();
}

bool flushPendingRouteLines() {
  if (s_pending_route_count == 0) {
    s_last_route_flush_ms = millis();
    return true;
  }
  services::PersistentStorageLock lock;
  if (!LittleFS.begin(false)) {
    return false;
  }
  File f = LittleFS.open(kRoutePersistentPath, "a");
  if (!f) {
    return false;
  }
  bool writes_ok = true;
  for (size_t i = 0; i < s_pending_route_count; ++i) {
    if (f.print(s_pending_route_lines[i]) != strlen(s_pending_route_lines[i])) {
      writes_ok = false;
      break;
    }
  }
  f.close();
  if (!writes_ok) {
    return false;
  }
  s_persisted_route_write_count += s_pending_route_count;
  s_pending_route_count = 0;
  s_last_route_flush_ms = millis();

  if (s_persisted_route_write_count >= kRoutePersistentRewriteEveryWrites) {
    rewritePersistentRouteCacheFile();
    s_persisted_route_write_count = 0;
  }
  return true;
}

void savePersistentRoute(const char* callsign, const char* dep, const char* dest,
                         uint32_t updated_unix) {
  if (callsign == nullptr || dep == nullptr || dest == nullptr || callsign[0] == '\0' ||
      dep[0] == '\0' || dest[0] == '\0') {
    return;
  }

  loadPersistentRouteCache();

  int slot = findPersistedRouteSlot(callsign);
  if (slot >= 0 && updated_unix != 0 &&
      s_persisted_routes[slot].updated_unix >= updated_unix) {
    return;
  }
  if (slot < 0) {
    slot = static_cast<int>(pickPersistedRouteSlotForInsert());
  }

  uint32_t now_unix = updated_unix != 0 ? updated_unix :
      static_cast<uint32_t>(timeSync_getUnixTime());
  if (now_unix == 0) {
    now_unix = static_cast<uint32_t>(time(nullptr));
  }

  strlcpy(s_persisted_routes[slot].callsign, callsign,
          sizeof(s_persisted_routes[slot].callsign));
  strlcpy(s_persisted_routes[slot].dep, dep, sizeof(s_persisted_routes[slot].dep));
  strlcpy(s_persisted_routes[slot].dest, dest, sizeof(s_persisted_routes[slot].dest));
  s_persisted_routes[slot].updated_unix = now_unix;
  s_persisted_routes[slot].valid = true;

  if (s_pending_route_count >= kMaxPendingRouteLines) {
    flushPendingRouteLines();
  }
  if (s_pending_route_count < kMaxPendingRouteLines) {
    snprintf(s_pending_route_lines[s_pending_route_count],
             sizeof(s_pending_route_lines[0]), "%lu,%s,%s,%s\n",
             static_cast<unsigned long>(now_unix), callsign, dep, dest);
    ++s_pending_route_count;
  }

  const unsigned long now_ms = millis();
  if (s_last_route_flush_ms == 0 ||
      now_ms - s_last_route_flush_ms >= kRouteFlushIntervalMs) {
    flushPendingRouteLines();
  }
}

bool checkPersistentRouteCache(const Aircraft& ac, char* dep_out, size_t dep_len,
                               char* dest_out, size_t dest_len,
                               RouteQuality* quality_out) {
  dep_out[0] = '\0';
  dest_out[0] = '\0';
  if (quality_out != nullptr) {
    *quality_out = RouteQuality::kUnknown;
  }

  if (ac.callsign[0] == '\0') {
    return false;
  }

  loadPersistentRouteCache();
  const int slot = findPersistedRouteSlot(ac.callsign);
  if (slot < 0) {
    return false;
  }

  const uint32_t now_unix = static_cast<uint32_t>(timeSync_getUnixTime());
  if (now_unix > 0 &&
      s_persisted_routes[slot].updated_unix + kRoutePersistentRetentionSec < now_unix) {
    s_persisted_routes[slot].valid = false;
    return false;
  }

  const RouteQuality q = validateRouteDirection(
      ac, s_persisted_routes[slot].dep, s_persisted_routes[slot].dest);
  if (q == RouteQuality::kConfirmed || q == RouteQuality::kInvalid) {
    strlcpy(dep_out, s_persisted_routes[slot].dep, dep_len);
    strlcpy(dest_out, s_persisted_routes[slot].dest, dest_len);
    if (quality_out != nullptr) {
      *quality_out = q;
    }
    return true;
  }
  return false;
}

}  // namespace

bool preserveFlightHistoryRoute(const char* callsign, const char* dep, const char* dest,
                                uint32_t last_seen_unix) {
  if (callsign == nullptr || dep == nullptr || dest == nullptr || callsign[0] == '\0' ||
      dep[0] == '\0' || dest[0] == '\0' || last_seen_unix == 0) {
    return true;
  }
  savePersistentRoute(callsign, dep, dest, last_seen_unix);
  return flushPendingRouteLines();
}

void setPollFn(PollFn fn) { s_poll_fn = fn; }

bool hasAirlabsApiKey() {
  loadAirlabsApiKeyIfNeeded();
  return s_airlabs_api_key[0] != '\0';
}

bool getAirlabsApiKeyMasked(char* out, size_t out_len) {
  if (out == nullptr || out_len == 0) {
    return false;
  }
  out[0] = '\0';

  loadAirlabsApiKeyIfNeeded();
  if (s_airlabs_api_key[0] == '\0') {
    return false;
  }

  const size_t n = strlen(s_airlabs_api_key);
  if (n <= 8) {
    strlcpy(out, "********", out_len);
    return true;
  }

  snprintf(out, out_len, "%.4s***%.4s", s_airlabs_api_key, s_airlabs_api_key + (n - 4));
  return true;
}

bool saveAirlabsApiKeyFromPortal(const char* api_key) {
  char cleaned[kAirlabsApiKeyMaxLen + 1];
  if (!sanitizeAirlabsApiKey(api_key, cleaned, sizeof(cleaned))) {
    return false;
  }

  Preferences prefs;
  if (!prefs.begin(kAdsbPrefsNamespace, false)) {
    return false;
  }

  bool ok = true;
  if (cleaned[0] == '\0') {
    ok = prefs.remove(kAirlabsApiKeyPref);
  } else {
    ok = prefs.putString(kAirlabsApiKeyPref, cleaned) > 0;
  }
  prefs.end();
  if (!ok) {
    return false;
  }

  strlcpy(s_airlabs_api_key, cleaned, sizeof(s_airlabs_api_key));
  s_airlabs_key_loaded = true;
  return true;
}

void clearAirlabsApiKeyFromPortal() {
  Preferences prefs;
  if (prefs.begin(kAdsbPrefsNamespace, false)) {
    prefs.remove(kAirlabsApiKeyPref);
    prefs.end();
  }
  s_airlabs_api_key[0] = '\0';
  s_airlabs_key_loaded = true;
}

size_t aircraftCount() {
#if defined(ESP32)
  portENTER_CRITICAL(&s_aircraft_mux);
#endif
  const size_t count = s_aircraft_count;
#if defined(ESP32)
  portEXIT_CRITICAL(&s_aircraft_mux);
#endif
  return count;
}

const Aircraft* aircraftList() { return s_aircraft; }

void copyAircraftSnapshot(Aircraft* out, size_t max_count, size_t* out_count) {
  if (out_count != nullptr) {
    *out_count = 0;
  }
  if (out == nullptr || max_count == 0) {
    return;
  }

#if defined(ESP32)
  portENTER_CRITICAL(&s_aircraft_mux);
#endif
  const size_t capped_count = (s_aircraft_count > max_count) ? max_count : s_aircraft_count;
  for (size_t i = 0; i < capped_count; ++i) {
    out[i] = s_aircraft[i];
  }
#if defined(ESP32)
  portEXIT_CRITICAL(&s_aircraft_mux);
#endif
  if (out_count != nullptr) {
    *out_count = capped_count;
  }
}

float maxGroundSpeedKnots() {
  float max_knots = 0.0f;
#if defined(ESP32)
  portENTER_CRITICAL(&s_aircraft_mux);
#endif
  for (size_t i = 0; i < s_aircraft_count; ++i) {
    if (s_aircraft[i].gs_knots > max_knots) {
      max_knots = s_aircraft[i].gs_knots;
    }
  }
#if defined(ESP32)
  portEXIT_CRITICAL(&s_aircraft_mux);
#endif
  return max_knots;
}

bool fetchUpdate(double center_lat, double center_lon, float fetch_radius_km) {
  const unsigned long now = millis();
  if (s_next_fetch_allowed_ms != 0 &&
      static_cast<long>(now - s_next_fetch_allowed_ms) < 0) {
    return false;
  }

  // Initialize boot time on first fetch
  if (s_boot_time_ms == 0) {
    s_boot_time_ms = millis();
  }

  s_total_http_requests++;

  const float dist_nm = kmToNauticalMiles(fetch_radius_km);

  String url = kApiBase;
  url += String(center_lat, 6);
  url += "/lon/";
  url += String(center_lon, 6);
  url += "/dist/";
  url += String(dist_nm, 1);
  JsonDocument doc;
  bool parsed_ok = false;
  int last_code = HTTPC_ERROR_CONNECTION_REFUSED;
  char response_msg[32] = "";
  for (uint8_t attempt = 1; attempt <= kRequestRetryCount; ++attempt) {
    pollNetwork();

    if (WiFi.status() != WL_CONNECTED) {
      last_code = HTTPC_ERROR_CONNECTION_LOST;
      if (attempt < kRequestRetryCount) {
        delay(kRetryDelayMs);
      }
      continue;
    }
    if (ESP.getFreeHeap() < kMinHeapForTlsBytes) {
      PR_SERIAL.printf("adsb: skipping TLS — low heap (%u bytes)\n", ESP.getFreeHeap());
      last_code = HTTPC_ERROR_CONNECTION_REFUSED;
      break;
    }

#if defined(ESP32)
    const uint32_t largest_block = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    if (largest_block < kMinLargestBlockForTlsBytes) {
      PR_SERIAL.printf("adsb: skipping TLS — fragmented heap (largest=%u free=%u)\n",
                    largest_block, ESP.getFreeHeap());
      last_code = HTTPC_ERROR_CONNECTION_REFUSED;
      break;
    }
#endif

    // Hold the LittleFS lock across the whole socket lifetime: a stale/half-torn-down
    // WiFiClientSecure fd can otherwise collide with a concurrently-opened LittleFS fd
    // and corrupt LittleFS's open-file list (assert failed: lfs_file_close ...).
    services::PersistentStorageLock lock;
    WiFiClientSecure client;
    client.setInsecure();  // Skip cert verify to reduce memory
    client.setTimeout(kRequestTimeoutMs);
    client.setHandshakeTimeout(kTlsHandshakeTimeoutSec);

    HTTPClient http;
    if (!http.begin(client, url)) {
      last_code = HTTPC_ERROR_CONNECTION_REFUSED;
      if (attempt < kRequestRetryCount) {
        delay(kRetryDelayMs);
      }
      continue;
    }

    http.addHeader("Accept", "application/json");
    http.addHeader("Accept-Encoding", "identity");
    http.setUserAgent("ESP32-Plane-Radar/1.0");
    http.setReuse(false);
    http.setConnectTimeout(kConnectAttemptMs);
    http.setTimeout(kRequestTimeoutMs);
    const int code = http.GET();
    last_code = code;
    if (code == HTTP_CODE_OK) {
      s_successful_http_responses++;
      JsonDocument filter;
      filter["msg"] = true;
      filter["total"] = true;
      filter["ac"][0]["lat"] = true;
      filter["ac"][0]["lon"] = true;
      filter["ac"][0]["true_heading"] = true;
      filter["ac"][0]["mag_heading"] = true;
      filter["ac"][0]["track"] = true;
      filter["ac"][0]["dir"] = true;
      filter["ac"][0]["gs"] = true;
      filter["ac"][0]["tas"] = true;
      filter["ac"][0]["ias"] = true;
      filter["ac"][0]["alt_baro"] = true;
      filter["ac"][0]["alt_geom"] = true;
      filter["ac"][0]["flight"] = true;
      filter["ac"][0]["hex"] = true;
      filter["ac"][0]["t"] = true;
      filter["ac"][0]["squawk"] = true;
      filter["ac"][0]["category"] = true;
      filter["ac"][0]["baro_rate"] = true;
      filter["ac"][0]["geom_rate"] = true;
      filter["ac"][0]["vert_rate"] = true;
      filter["ac"][0]["roc"] = true;
      doc.clear();
        String payload = http.getString();
      recordPayloadBytes(payload.length());
      const DeserializationError err =
          deserializeJson(doc, payload,
                          DeserializationOption::Filter(filter));
      http.end();
      if (!err) {
        const char* msg = doc["msg"] | "";
        strlcpy(response_msg, msg, sizeof(response_msg));
        parsed_ok = true;
        break;
      }
      PR_SERIAL.printf("adsb: JSON parse error: %s\n", err.c_str());
      s_json_parse_errors++;
      last_code = HTTPC_ERROR_READ_TIMEOUT;
    } else {
      http.end();
      s_http_errors++;
    }

    if (attempt < kRequestRetryCount) {
      delay(kRetryDelayMs);
    }
  }

  if (!parsed_ok) {
    s_last_http_code = last_code;
    s_last_status_message[0] = '\0';
    PR_SERIAL.printf("adsb: HTTP %d\n", last_code);
    registerFetchFailure();
    return false;
  }

  s_last_http_code = HTTP_CODE_OK;
  strlcpy(s_last_status_message, response_msg, sizeof(s_last_status_message));

  JsonArray ac = doc["ac"].as<JsonArray>();
  if (ac.isNull()) {
    ++s_protocol_errors;
    PR_SERIAL.printf("adsb: missing ac array (msg=%s)\n",
                     s_last_status_message[0] != '\0' ? s_last_status_message : "<empty>");
    registerFetchFailure();
    return false;
  }

  Aircraft next_aircraft[kMaxAircraft];
  size_t n = 0;
  for (JsonObject plane : ac) {
    if (n >= kMaxAircraft) {
      break;
    }
    if (!plane["lat"].is<float>() || !plane["lon"].is<float>()) {
      continue;
    }
    if (isOnGround(plane) && !ui::radar::showGroundAircraft()) {
      continue;
    }

    next_aircraft[n].lat = plane["lat"].as<float>();
    next_aircraft[n].lon = plane["lon"].as<float>();
    next_aircraft[n].nose_deg = pickNoseHeading(plane);
    next_aircraft[n].track_valid = pickTrackHeading(plane, &next_aircraft[n].track_deg);
    next_aircraft[n].gs_knots = pickGroundSpeed(plane);
    next_aircraft[n].alt_ft = -1;
    next_aircraft[n].vert_rate_fpm = kInvalidVerticalRateFpm;
    next_aircraft[n].hex[0] = '\0';
    next_aircraft[n].squawk[0] = '\0';
    next_aircraft[n].category[0] = '\0';
    next_aircraft[n].dep_icao[0] = '\0';
    next_aircraft[n].dest_icao[0] = '\0';
    next_aircraft[n].route_quality = RouteQuality::kUnknown;
    fillTagFields(&next_aircraft[n], plane);
    copyJsonStringTrimmed(plane, "hex", next_aircraft[n].hex, sizeof(next_aircraft[n].hex));
    if (next_aircraft[n].hex[0] != '\0' && strcmp(next_aircraft[n].squawk, "1200") != 0) {
      RouteQuality cached_quality = RouteQuality::kUnknown;
      const bool cache_hit = checkRouteCache(next_aircraft[n].hex, next_aircraft[n].callsign,
                                             next_aircraft[n].dep_icao, sizeof(next_aircraft[n].dep_icao),
                                             next_aircraft[n].dest_icao, sizeof(next_aircraft[n].dest_icao),
                                             &cached_quality);
      if (cache_hit) {
        next_aircraft[n].route_quality = cached_quality;
      } else {
        RouteQuality persisted_quality = RouteQuality::kUnknown;
        if (checkPersistentRouteCache(next_aircraft[n],
                                      next_aircraft[n].dep_icao,
                                      sizeof(next_aircraft[n].dep_icao),
                                      next_aircraft[n].dest_icao,
                                      sizeof(next_aircraft[n].dest_icao),
                                      &persisted_quality)) {
          next_aircraft[n].route_quality = persisted_quality;
          cacheRoute(next_aircraft[n].hex, next_aircraft[n].callsign,
                     next_aircraft[n].dep_icao, next_aircraft[n].dest_icao,
                     persisted_quality, kRouteCacheTtlMs);
        } else if (config::kEnableRouteLookups && next_aircraft[n].callsign[0] != '\0' &&
                   next_aircraft[n].track_valid && next_aircraft[n].gs_knots >= 100.0f &&
                   static_cast<long>(now - s_last_route_lookup_ms) >=
                       static_cast<long>(kRouteLookupThrottleMs)) {
          uint32_t hist_last_seen = 0;
          if (services::flight_history::lookupRecentRouteByCallsign(
                  next_aircraft[n].callsign,
                  next_aircraft[n].dep_icao, sizeof(next_aircraft[n].dep_icao),
                  next_aircraft[n].dest_icao, sizeof(next_aircraft[n].dest_icao),
                  &hist_last_seen)) {
            const RouteQuality hist_quality = validateRouteDirection(
                next_aircraft[n], next_aircraft[n].dep_icao, next_aircraft[n].dest_icao);
            if (hist_quality == RouteQuality::kConfirmed || hist_quality == RouteQuality::kInvalid) {
              next_aircraft[n].route_quality = hist_quality;
              cacheRoute(next_aircraft[n].hex, next_aircraft[n].callsign,
                         next_aircraft[n].dep_icao, next_aircraft[n].dest_icao,
                         hist_quality, kRouteCacheTtlMs);
            }
          }

          if (next_aircraft[n].route_quality == RouteQuality::kUnknown) {
            s_last_route_lookup_ms = now;
            next_aircraft[n].route_quality = lookupAirlabsRoute(
                next_aircraft[n], next_aircraft[n].dep_icao, sizeof(next_aircraft[n].dep_icao),
                next_aircraft[n].dest_icao, sizeof(next_aircraft[n].dest_icao));
          }
        }
      }
    }
    ++n;
  }

  copyAircraftIntoShared(next_aircraft, n);
  s_last_aircraft_count = static_cast<uint32_t>(n);
  for (size_t i = 0; i < n; ++i) {
    recordUniqueAircraftSeen(next_aircraft[i].hex);
  }
  if (n == 0) {
    ++s_successful_empty_responses;
    ++s_consecutive_empty_responses;
  } else {
    s_consecutive_empty_responses = 0;
    s_last_nonempty_response_ms = millis();
  }
#if PLANE_RADAR_ENABLE_FLIGHT_HISTORY
  if (ui::radar::flightHistoryEnabled()) {
    services::flight_history::observeSnapshot(next_aircraft, n);
  }
#endif
  registerFetchSuccess();
  return true;
}

uint64_t totalPayloadBytes() { return s_total_payload_bytes; }

Stats getStats() {
  Stats stats;
  stats.total_http_requests = s_total_http_requests;
  stats.successful_http_responses = s_successful_http_responses;
  stats.successful_empty_responses = s_successful_empty_responses;
  stats.consecutive_empty_responses = s_consecutive_empty_responses;
  stats.consecutive_fetch_failures = s_consecutive_fetch_failures;
  stats.http_errors = s_http_errors;
  stats.protocol_errors = s_protocol_errors;
  stats.json_parse_errors = s_json_parse_errors;
  stats.last_aircraft_count = s_last_aircraft_count;
  stats.currently_tracked = s_aircraft_count;
  stats.total_aircraft_tracked_since_boot = s_total_aircraft_tracked_since_boot;
  stats.boot_time_ms = (s_boot_time_ms == 0) ? millis() : millis() - s_boot_time_ms;
  stats.last_nonempty_response_ms = s_last_nonempty_response_ms;
  stats.last_http_code = s_last_http_code;
  strlcpy(stats.last_status_message, s_last_status_message,
          sizeof(stats.last_status_message));
  return stats;
}

uint32_t payloadBytesPerHour() { return rollingPayloadBytesLastHour(); }

// Called from main loop. Does at most one AirLabs route lookup, throttled by kRouteLookupThrottleMs.
void tickRouteUpdates() {
  if (!config::kEnableRouteLookups) return;  // Feature flag in config.h
  if (WiFi.status() != WL_CONNECTED) return;

  // Throttle lookups to avoid UI stalls: one lookup per kRouteLookupThrottleMs
  const unsigned long now_ms = millis();
  if (s_last_route_lookup_ms != 0 &&
      static_cast<long>(now_ms - s_last_route_lookup_ms) < static_cast<long>(kRouteLookupThrottleMs)) {
    return;
  }

  for (size_t i = 0; i < s_aircraft_count; ++i) {
    if (s_aircraft[i].hex[0] == '\0') continue;
    if (s_aircraft[i].callsign[0] == '\0') continue;  // Need callsign for route lookup
    if (strcmp(s_aircraft[i].squawk, "1200") == 0) continue;
    if (!s_aircraft[i].track_valid) continue;
    if (s_aircraft[i].gs_knots < 100.0f) continue;
    if (s_aircraft[i].route_quality == RouteQuality::kConfirmed) continue;
    // Cache hit (positive or negative) — only promote valid origin/destination pairs.
    RouteQuality cached_quality = RouteQuality::kUnknown;
    if (checkRouteCache(s_aircraft[i].hex, s_aircraft[i].callsign,
                        s_aircraft[i].dep_icao, sizeof(s_aircraft[i].dep_icao),
                        s_aircraft[i].dest_icao, sizeof(s_aircraft[i].dest_icao),
                        &cached_quality)) {
      s_aircraft[i].route_quality = cached_quality;
      if (cached_quality == RouteQuality::kConfirmed) {
        PR_SERIAL.printf("adsb: [%s] route: %s->%s (cached)\n",
                      s_aircraft[i].callsign, s_aircraft[i].dep_icao, s_aircraft[i].dest_icao);
      } else if (cached_quality == RouteQuality::kInvalid) {
        PR_SERIAL.printf("adsb: [%s] route invalid (cached): %s->%s\n",
                      s_aircraft[i].callsign, s_aircraft[i].dep_icao, s_aircraft[i].dest_icao);
      }
      continue;
    }

    RouteQuality persisted_quality = RouteQuality::kUnknown;
    if (checkPersistentRouteCache(s_aircraft[i],
                                  s_aircraft[i].dep_icao, sizeof(s_aircraft[i].dep_icao),
                                  s_aircraft[i].dest_icao, sizeof(s_aircraft[i].dest_icao),
                                  &persisted_quality)) {
      s_aircraft[i].route_quality = persisted_quality;
      cacheRoute(s_aircraft[i].hex, s_aircraft[i].callsign,
                 s_aircraft[i].dep_icao, s_aircraft[i].dest_icao,
                 persisted_quality, kRouteCacheTtlMs);
      continue;
    }

    uint32_t hist_last_seen = 0;
    if (services::flight_history::lookupRecentRouteByCallsign(
            s_aircraft[i].callsign,
            s_aircraft[i].dep_icao, sizeof(s_aircraft[i].dep_icao),
            s_aircraft[i].dest_icao, sizeof(s_aircraft[i].dest_icao),
            &hist_last_seen)) {
      const RouteQuality hist_quality = validateRouteDirection(
          s_aircraft[i], s_aircraft[i].dep_icao, s_aircraft[i].dest_icao);
      if (hist_quality == RouteQuality::kConfirmed || hist_quality == RouteQuality::kInvalid) {
        s_aircraft[i].route_quality = hist_quality;
        cacheRoute(s_aircraft[i].hex, s_aircraft[i].callsign,
                   s_aircraft[i].dep_icao, s_aircraft[i].dest_icao,
                   hist_quality, kRouteCacheTtlMs);
        continue;
      }
    }

    // One live API call at a time; later cycles handle remaining uncached aircraft.
    s_last_route_lookup_ms = now_ms;
    s_aircraft[i].route_quality = lookupAirlabsRoute(
        s_aircraft[i], s_aircraft[i].dep_icao, sizeof(s_aircraft[i].dep_icao),
        s_aircraft[i].dest_icao, sizeof(s_aircraft[i].dest_icao));
    return;
  }
}

}  // namespace services::adsb
