#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "services/adsb_client.h"

namespace services::flight_history {

#pragma pack(push, 1)
struct FlightHistoryRecord {
  uint32_t first_seen_unix = 0;
  uint32_t last_seen_unix = 0;
  uint16_t sightings = 0;
  uint16_t track_samples = 0;
  uint16_t max_speed_x10 = 0;
  uint16_t min_range_dm = 65535;
  uint16_t first_bearing_deg10 = 65535;
  uint16_t last_bearing_deg10 = 65535;
  uint16_t total_turn_deg10 = 0;
  int16_t first_track_deg10 = -1;
  int16_t last_track_deg10 = -1;
  int16_t max_abs_vert_rate_fpm = 0;
  int32_t max_alt_ft = -1;
  char hex[7] = {};
  char callsign[9] = {};
  char squawk[8] = {};
  char dep_icao[5] = {};
  char dest_icao[5] = {};
  char location_name[13] = {};  // active saved location when the flight was first seen
  uint8_t legacy_route_source = 0;
};
#pragma pack(pop)

struct HistoryStorageStats {
  uint32_t record_count = 0;
  uint32_t file_count = 0;
  uint32_t used_bytes = 0;
  uint32_t total_bytes = 0;
};

void init();
void observeSnapshot(const services::adsb::Aircraft* aircraft, size_t count);
void loadRecords(std::vector<FlightHistoryRecord>& out, HistoryStorageStats* stats = nullptr);
bool lookupRecentRouteByCallsign(const char* callsign, char* dep_out, size_t dep_len,
                                 char* dest_out, size_t dest_len,
                                 uint32_t* last_seen_unix = nullptr);
bool clearAll();

}  // namespace services::flight_history