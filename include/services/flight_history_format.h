#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

#include "services/flight_history.h"

namespace services::flight_history::format {

#pragma pack(push, 1)
struct RecordV1 {
  uint32_t first_seen_unix;
  uint32_t last_seen_unix;
  uint16_t sightings;
  uint16_t track_samples;
  uint16_t max_speed_x10;
  uint16_t min_range_dm;
  uint16_t first_bearing_deg10;
  uint16_t last_bearing_deg10;
  uint16_t total_turn_deg10;
  int16_t first_track_deg10;
  int16_t last_track_deg10;
  int16_t max_abs_vert_rate_fpm;
  int32_t max_alt_ft;
  char hex[7];
  char callsign[9];
  char squawk[8];
};

struct RecordV2 {
  uint32_t first_seen_unix;
  uint32_t last_seen_unix;
  uint16_t sightings;
  uint16_t track_samples;
  uint16_t max_speed_x10;
  uint16_t min_range_dm;
  uint16_t first_bearing_deg10;
  uint16_t last_bearing_deg10;
  uint16_t total_turn_deg10;
  int16_t first_track_deg10;
  int16_t last_track_deg10;
  int16_t max_abs_vert_rate_fpm;
  int32_t max_alt_ft;
  char hex[7];
  char callsign[9];
  char squawk[8];
  char dep_icao[5];
  char dest_icao[5];
};

struct RecordV3 {
  RecordV2 base;
  char location_name[13];
};
#pragma pack(pop)

static_assert(sizeof(RecordV3) + 1 == sizeof(FlightHistoryRecord),
              "History V3 must match the prefix of V4");

inline void discardRetiredProviderRoute(FlightHistoryRecord& record) {
  // Source 2 was a retired provider; never reuse its routes as AirLabs data.
  if (record.legacy_route_source == 2) {
    record.dep_icao[0] = '\0';
    record.dest_icao[0] = '\0';
    record.legacy_route_source = 0;
  }
}

enum class Version { kInvalid, kV1, kV2, kV3, kV4 };

inline Version classify(const char* path, size_t size) {
  if (path == nullptr || size == 0) return Version::kInvalid;
  const size_t path_len = strlen(path);
  if (path_len >= 7 && strcmp(path + path_len - 7, ".v4.bin") == 0) {
    return size % sizeof(FlightHistoryRecord) == 0 ? Version::kV4 : Version::kInvalid;
  }
  if (size % sizeof(RecordV3) == 0) return Version::kV3;
  if (size % sizeof(RecordV2) == 0) return Version::kV2;
  if (size % sizeof(RecordV1) == 0) return Version::kV1;
  return Version::kInvalid;
}

}  // namespace services::flight_history::format
