#include <cassert>
#include <cmath>
#include <cstring>

#include "services/nearby_airports_associate.h"
#include "services/nearby_airports_bounds.h"
#include "services/nearby_airports_parse.h"
#include "services/nearby_airports_plan.h"

using namespace services::nearby_airports;
using namespace services::nearby_airports::detail;

int main() {
  JsonDocument doc;
  assert(!deserializeJson(doc, R"({
    "airport":{"TYPE_CODE":"AD","PRIVATEUSE":0},
    "private":{"TYPE_CODE":"AD","PRIVATEUSE":1},
    "heli":{"TYPE_CODE":"HP","PRIVATEUSE":0},
    "sea":{"TYPE_CODE":"SP","PRIVATEUSE":0},
    "unknown":{"TYPE_CODE":"AD"},
    "airport_row":{"attributes":{"GLOBAL_ID":"F217CCBC-5F1C-4905-9EE8-CCB82259CE68",
       "IDENT":"TOL","ICAO_ID":"KTOL","TYPE_CODE":"AD","PRIVATEUSE":0},
       "geometry":{"x":-83.8,"y":41.5}},
    "runway_row":{"attributes":{"GLOBAL_ID":"9BCEB5C0-5708-4083-B69C-B0F47B6CDC62",
       "AIRPORT_ID":"F217CCBC-5F1C-4905-9EE8-CCB82259CE68","COMP_CODE":"ASPH"},
       "geometry":{"rings":[[[-94.0001,39.0],[-94.0,39.0],[-94.0,39.01],
                               [-94.0001,39.01],[-94.0001,39.0]]]}},
    "runway":[[-94.0001,39.0],[-94.0,39.0],[-94.0,39.01],
               [-94.0001,39.01],[-94.0001,39.0]]
  })"));
  assert(airportCategory(doc["airport"].as<JsonObjectConst>()) == 0);
  assert(airportCategory(doc["private"].as<JsonObjectConst>()) == kPrivate);
  assert(airportCategory(doc["heli"].as<JsonObjectConst>()) == kHeliport);
  assert(airportCategory(doc["sea"].as<JsonObjectConst>()) == kSeaplane);
  assert(airportCategory(doc["unknown"].as<JsonObjectConst>()) == kUnknownAccess);
  assert(runwaySurface("GRASS") == 1);
  assert(runwaySurface("DIRT") == 1);
  assert(runwaySurface("GRAVE") == 1);
  assert(runwaySurface("TURF+DIRT") == 1);
  assert(runwaySurface("ASPH") == 2);
  assert(runwaySurface("ASP+GRS") == 2);
  assert(runwaySurface("UNK") == 0);
  assert(runwaySurface("SOMETHING_NEW") == 0);

  Feature airport_row{};
  Feature runway_row{};
  assert(airportFeature(doc["airport_row"].as<JsonObjectConst>(), &airport_row));
  assert(std::strcmp(airport_row.ident, "KTOL") == 0 && airport_row.pending);
  assert(runwayFeature(doc["runway_row"].as<JsonObjectConst>(), &runway_row));
  assert(runway_row.has_geometry && runway_row.surface == 2);
  assert(std::memcmp(airport_row.id, runway_row.airport_id, 16) == 0);
  assert(!airportFeature(doc["airport"].as<JsonObjectConst>(), &airport_row));

  Feature runway{};
  assert(runwayEndpoints(doc["runway"].as<JsonArrayConst>(), &runway));
  assert(std::abs(runway.lat_a - runway.lat_b) > 99900);
  assert(std::abs(runway.lon_a - runway.lon_b) < 10);
  char ident[5];
  assert(identifier("KABC", "ABC", ident, sizeof(ident)));
  assert(std::strcmp(ident, "KABC") == 0);
  assert(identifier("", "1g0", ident, sizeof(ident)));
  assert(std::strcmp(ident, "1G0") == 0);
  assert(!identifier("too-long", "", ident, sizeof(ident)));

  uint8_t id[16];
  assert(uuid("F217CCBC-5F1C-4905-9EE8-CCB82259CE68", id));
  char formatted[37];
  formatUuid(id, formatted, sizeof(formatted));
  assert(std::strcmp(formatted, "F217CCBC-5F1C-4905-9EE8-CCB82259CE68") == 0);
  assert(!uuid("F217CCBC-5F1C-4905-9EE8-CCB82259CE6Z", id));

  Feature mapped[4]{};
  assert(uuid("F217CCBC-5F1C-4905-9EE8-CCB82259CE68", mapped[0].id));
  mapped[0].category = kPrivate;
  for (int i = 1; i < 4; ++i) {
    mapped[i].runway = true;
    mapped[i].surface = 1;
    std::memcpy(mapped[i].airport_id, mapped[0].id, 16);
  }
  mapped[3].airport_id[0] ^= 0xff;
  associateRunways(mapped, 4);
  assert(mapped[0].category == (kPrivate | kTurfOnly));
  assert(mapped[1].category == (kPrivate | kTurfOnly));
  assert(mapped[3].airport_index == UINT16_MAX);
  assert(mapped[3].category == (kUnknownAccess | kUnknownSurface));
  mapped[2].surface = 2;
  associateRunways(mapped, 4);
  assert(mapped[0].category == kPrivate);
  mapped[2].surface = 0;
  associateRunways(mapped, 4);
  assert(mapped[0].category == (kPrivate | kUnknownSurface));
  mapped[0].category = kUnknownAccess;
  std::strcpy(mapped[0].ident, "KTOL");
  mapped[2].surface = 2;
  associateRunways(mapped, 4);
  assert(mapped[0].category == 0 && mapped[1].category == 0);

  Bounds bounds[8]{};
  assert(coverageBounds(40, -80, 20, 0, bounds) == 1);
  assert(bounds[0].west < -80 && bounds[0].east > -80);
  assert(coverageBounds(40, -80, 20, 10, bounds) == 4);
  assert(coverageBounds(50, 179.99, 20, 0, bounds) == 2);
  const size_t wrapped = coverageBounds(50, 179.99, 20, 10, bounds);
  assert(wrapped >= 4 && wrapped <= 8);
  for (size_t i = 0; i < wrapped; ++i) {
    assert(bounds[i].west >= -180 && bounds[i].east <= 180);
    assert(bounds[i].west < bounds[i].east);
  }

  assert(retryDelayMs(1) == 15000);
  assert(retryDelayMs(2) == 30000);
  assert(retryDelayMs(3) == 60000);
  assert(retryDelayMs(100) == 60000);

  int requests = 0;
  int commits = 0;
  auto fetch = [&](bool, int previous) { ++requests; assert(previous == 2); return true; };
  auto commit = [&] { ++commits; return true; };
  assert(ensureCoverage(2, 1, fetch, commit));
  assert(requests == 0 && commits == 0);
  assert(ensureCoverage(2, 3, fetch, commit));
  assert(requests == 2 && commits == 1);
  requests = 0;
  commits = 0;
  assert(!ensureCoverage(2, 3, [&](bool is_runway, int) {
    ++requests;
    return !is_runway;
  }, commit));
  assert(requests == 2 && commits == 0);
}
