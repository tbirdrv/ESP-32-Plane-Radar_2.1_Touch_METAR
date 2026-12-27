#pragma once

#include <cstddef>
#include <cstdint>

#include "services/adsb_polling.h"

namespace services::adsb {

enum class RouteQuality : uint8_t {
  kUnknown = 0,      // Not looked up or genuinely ambiguous (80-120° bearing diff)
  kInferred = 1,     // Unused, reserved
  kConfirmed = 2,    // Bearing matches route (≤80° diff)
  kInvalid = 3,      // Bearing doesn't match (≥120° diff)
  kError = 4,        // Lookup failed (API error, network issue, heap low, etc)
  kNotFound = 5,     // API returned success but no route in database
  kDistanceRejected = 6,  // Route doesn't pass within 100nm of configured location
};

struct Aircraft {
  float lat;
  float lon;
  float nose_deg;
  float track_deg;
  bool track_valid;
  float gs_knots;
  bool gs_valid;
  int32_t alt_ft;
  int32_t vert_rate_fpm;
  char hex[7];
  char callsign[9];
  char type[5];
  char alt[12];
  char squawk[8];
  char category[12];
  char dep_icao[5];
  char dest_icao[5];
  RouteQuality route_quality;
};

constexpr int32_t kInvalidVerticalRateFpm = -1000000;

constexpr size_t kMaxAircraft = 32;
constexpr uint64_t kSnapshotStaleAfterSec = 15;

size_t aircraftCount();
const Aircraft* aircraftList();
void copyAircraftSnapshot(Aircraft* out, size_t max_count, size_t* out_count);
TrafficSpeedSummary trafficSpeedSummary();

/** Hook invoked during long HTTP I/O (e.g. wifiLoop). Optional. */
using PollFn = void (*)();
void setPollFn(PollFn fn);

bool hasAirlabsApiKey();
bool getAirlabsApiKeyMasked(char* out, size_t out_len);
bool saveAirlabsApiKeyFromPortal(const char* api_key);
void clearAirlabsApiKeyFromPortal();

bool fetchUpdate(double center_lat, double center_lon, float fetch_radius_km);
bool preserveFlightHistoryRoute(const char* callsign, const char* dep, const char* dest,
                               uint32_t last_seen_unix);
uint64_t totalPayloadBytes();

// Stats structure
struct Stats {
  uint32_t total_http_requests = 0;
  uint32_t successful_http_responses = 0;
  uint32_t successful_empty_responses = 0;
  uint32_t consecutive_empty_responses = 0;
  uint32_t consecutive_fetch_failures = 0;
  uint32_t http_errors = 0;
  uint32_t protocol_errors = 0;
  uint32_t json_parse_errors = 0;
  uint32_t last_aircraft_count = 0;
  uint32_t currently_tracked = 0;
  uint64_t total_aircraft_tracked_since_boot = 0;
  uint64_t boot_time_ms = 0;             // Time in ms since boot
  uint64_t last_nonempty_response_ms = 0;
  bool has_aircraft_snapshot = false;
  uint64_t aircraft_snapshot_age_sec = 0;
  int32_t last_http_code = 0;
  char last_status_message[32] = "";
};

inline bool isSnapshotStale(const Stats& stats) {
  return stats.has_aircraft_snapshot &&
         stats.aircraft_snapshot_age_sec >= kSnapshotStaleAfterSec;
}

// Get current stats
Stats getStats();
uint32_t payloadBytesPerHour();

}  // namespace services::adsb
