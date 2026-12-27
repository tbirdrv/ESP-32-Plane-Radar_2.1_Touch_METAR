#include <cassert>
#include <cstring>

#include "services/flight_history_format.h"

int main() {
  using namespace services::flight_history;
  using namespace services::flight_history::format;
  assert(classify("20261210.bin", sizeof(RecordV1)) == Version::kV1);
  assert(classify("20261210.bin", sizeof(RecordV2)) == Version::kV2);
  assert(classify("20261210.bin", sizeof(RecordV3)) == Version::kV3);
  assert(classify("20261210.v4.bin", sizeof(FlightHistoryRecord)) == Version::kV4);
  assert(classify("20261210.v4.bin", sizeof(RecordV3)) == Version::kInvalid);
  assert(classify("20261210.v4.bin", sizeof(FlightHistoryRecord) + 1) == Version::kInvalid);
  assert(classify("20261210.bin", 0) == Version::kInvalid);

  RecordV3 old = {};
  old.base.first_seen_unix = 123;
  std::strcpy(old.base.callsign, "EIN17A");
  std::strcpy(old.base.dep_icao, "EIDW");
  std::strcpy(old.base.dest_icao, "EGLL");
  std::strcpy(old.location_name, "Home");
  FlightHistoryRecord restored = {};
  std::memcpy(&restored, &old, sizeof(old));
  assert(restored.first_seen_unix == 123);
  assert(std::strcmp(restored.callsign, "EIN17A") == 0);
  assert(std::strcmp(restored.dep_icao, "EIDW") == 0);
  assert(std::strcmp(restored.dest_icao, "EGLL") == 0);
  assert(std::strcmp(restored.location_name, "Home") == 0);
  assert(restored.legacy_route_source == 0);

  restored.legacy_route_source = 1;
  discardRetiredProviderRoute(restored);
  assert(std::strcmp(restored.dep_icao, "EIDW") == 0);
  assert(std::strcmp(restored.dest_icao, "EGLL") == 0);
  assert(restored.legacy_route_source == 1);

  restored.legacy_route_source = 2;
  discardRetiredProviderRoute(restored);
  assert(restored.dep_icao[0] == '\0');
  assert(restored.dest_icao[0] == '\0');
  assert(restored.legacy_route_source == 0);
  assert(restored.first_seen_unix == 123);
  assert(std::strcmp(restored.callsign, "EIN17A") == 0);
}
