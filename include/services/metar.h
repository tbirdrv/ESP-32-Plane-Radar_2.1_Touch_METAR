#pragma once

#include <cstddef>
#include <cstdint>

namespace services::metar {

constexpr size_t kMaxSelectedAirports = 20;
constexpr size_t kNearbyAirportCount = 30;

struct NearbyAirport {
  char ident[5] = "";
  char name[48] = "";
  double lat = 0.0;
  double lon = 0.0;
  float distance_km = 0.0f;
  bool selected = false;
};

struct Report {
  char ident[5] = "";
  char name[48] = "";
  double latitude_deg = 0.0;
  double longitude_deg = 0.0;
  int32_t elevation_ft = 0;
  char category[8] = "";
  char wind_direction[8] = "";
  char visibility[12] = "";
  char weather[48] = "";
  char clouds[48] = "";
  char raw[192] = "";
  float wind_speed_kt = 0.0f;
  float wind_gust_kt = 0.0f;
  float temperature_c = 0.0f;
  float dewpoint_c = 0.0f;
  float altimeter_hpa = 0.0f;
  uint32_t observed_unix = 0;
  bool has_wind_speed = false;
  bool has_wind_gust = false;
  bool has_temperature = false;
  bool has_dewpoint = false;
  bool has_altimeter = false;
  bool has_location = false;
  bool has_elevation = false;
  bool invalid_wind_data = false;
  bool invalid_visibility_data = false;
  bool invalid_temperature_data = false;
  bool invalid_altimeter_data = false;
};

struct HistoryEntry {
  char ident[5] = "";
  char raw[192] = "";
  uint32_t received_at_unix = 0;
  uint32_t received_age_seconds = 0;
};

struct RefreshStatus {
  bool pending = false;
  bool queued = false;
  bool finished = false;
  bool succeeded = false;
  uint8_t completed_reports = 0;
  uint8_t total_reports = 0;
};

void init();
void poll();
bool refreshNow();
bool refreshPending();
void getRefreshStatus(RefreshStatus* out_status);
size_t historyCount();
bool copyHistoryEntry(size_t index, HistoryEntry* out_entry);

const char* baseAirport();
size_t selectedAirportCount();
bool selectedAirport(size_t index, char* out_ident, size_t out_length);
uint8_t metarDwellSeconds();
uint16_t radarDwellSeconds();
bool saveConfiguration(const char* base, const char* const* airports,
                       size_t airport_count, uint8_t metar_dwell_seconds,
                       uint16_t radar_dwell_seconds);
bool airportByIdent(const char* ident, NearbyAirport* airport);
bool nearbyAirports(const char* base, NearbyAirport* airports,
                    size_t capacity, size_t* count);
bool copyReport(size_t index, Report* out_report);

}  // namespace services::metar
