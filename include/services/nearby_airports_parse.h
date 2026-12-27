#pragma once

#include <ArduinoJson.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "services/nearby_airports.h"

namespace services::nearby_airports::detail {

inline bool uuid(const char* text, uint8_t* out) {
  if (text == nullptr || strlen(text) != 36) return false;
  size_t byte = 0;
  int high = -1;
  for (size_t i = 0; i < 36; ++i) {
    if (i == 8 || i == 13 || i == 18 || i == 23) {
      if (text[i] != '-') return false;
      continue;
    }
    const char c = text[i];
    const int value = c >= '0' && c <= '9' ? c - '0' :
                      c >= 'a' && c <= 'f' ? c - 'a' + 10 :
                      c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
    if (value < 0) return false;
    if (high < 0) high = value;
    else {
      out[byte++] = static_cast<uint8_t>((high << 4) | value);
      high = -1;
    }
  }
  return byte == 16 && high < 0;
}

inline void formatUuid(const uint8_t* id, char* out, size_t size) {
  snprintf(out, size,
           "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
           static_cast<unsigned>(id[0]), static_cast<unsigned>(id[1]),
           static_cast<unsigned>(id[2]), static_cast<unsigned>(id[3]),
           static_cast<unsigned>(id[4]), static_cast<unsigned>(id[5]),
           static_cast<unsigned>(id[6]), static_cast<unsigned>(id[7]),
           static_cast<unsigned>(id[8]), static_cast<unsigned>(id[9]),
           static_cast<unsigned>(id[10]), static_cast<unsigned>(id[11]),
           static_cast<unsigned>(id[12]), static_cast<unsigned>(id[13]),
           static_cast<unsigned>(id[14]), static_cast<unsigned>(id[15]));
}

inline bool identifier(const char* primary, const char* local, char* out, size_t size) {
  const char* values[] = {primary, local};
  for (const char* value : values) {
    if (value == nullptr) continue;
    const size_t length = strlen(value);
    if (length < 2 || length >= size) continue;
    bool valid = true;
    for (size_t i = 0; i < length; ++i) {
      char c = value[i];
      if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
      if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))) {
        valid = false;
        break;
      }
      out[i] = c;
    }
    if (valid) {
      out[length] = '\0';
      return true;
    }
  }
  out[0] = '\0';
  return false;
}

inline uint8_t airportCategory(JsonObjectConst attributes) {
  uint8_t category = 0;
  if (!attributes["PRIVATEUSE"].is<int>() ||
      (attributes["PRIVATEUSE"].as<int>() != 0 && attributes["PRIVATEUSE"].as<int>() != 1))
    category |= kUnknownAccess;
  else if (attributes["PRIVATEUSE"].as<int>() == 1) category |= kPrivate;
  const char* type = attributes["TYPE_CODE"] | "";
  if (strcmp(type, "HP") == 0) category |= kHeliport;
  else if (strcmp(type, "SP") == 0) category |= kSeaplane;
  else if (strcmp(type, "AD") != 0 && strcmp(type, "GL") != 0 &&
           strcmp(type, "UL") != 0) category |= kUnsupported;
  return category;
}

inline uint8_t runwaySurface(const char* surface) {
  if (surface == nullptr || surface[0] == '\0') return 0;
  if (strstr(surface, "ASP") != nullptr || strstr(surface, "CONC") != nullptr ||
      strcmp(surface, "BRICK") == 0 || strcmp(surface, "METAL") == 0 ||
      strcmp(surface, "DECK") == 0 || strcmp(surface, "ROOF") == 0 ||
      strcmp(surface, "WOOD") == 0 || strcmp(surface, "PSP") == 0) return 2;
  if (strcmp(surface, "GRASS") == 0 || strcmp(surface, "TURF") == 0 ||
      strcmp(surface, "TURF+DIRT") == 0 || strcmp(surface, "TURF+GRVL") == 0 ||
      strcmp(surface, "DIRT") == 0 || strcmp(surface, "SAND") == 0 ||
      strcmp(surface, "GRAVE") == 0 || strcmp(surface, "GRADE") == 0 ||
      strcmp(surface, "CORAL") == 0 || strcmp(surface, "CALICHE") == 0 ||
      strcmp(surface, "WATER") == 0) return 1;
  return 0;
}

inline bool point(JsonArrayConst value, int32_t* lat, int32_t* lon) {
  if (value.size() < 2 || !value[0].is<double>() || !value[1].is<double>()) return false;
  const double longitude = value[0].as<double>();
  const double latitude = value[1].as<double>();
  if (latitude < -90 || latitude > 90 || longitude < -180 || longitude > 180) return false;
  *lat = static_cast<int32_t>(lround(latitude * 1e7));
  *lon = static_cast<int32_t>(lround(longitude * 1e7));
  return true;
}

inline bool runwayEndpoints(JsonArrayConst ring, Feature* feature) {
  if (ring.size() < 4) return false;
  int32_t lat[4]{};
  int32_t lon[4]{};
  for (size_t i = 0; i < 4; ++i) {
    if (!point(ring[i].as<JsonArrayConst>(), &lat[i], &lon[i])) return false;
  }
  const double scale = cos(lat[0] * 1e-7 * 3.141592653589793 / 180.0);
  double best = 0;
  int edge = 0;
  for (int i = 0; i < 4; ++i) {
    const int next = (i + 1) % 4;
    const double dy = static_cast<double>(lat[next]) - lat[i];
    const double dx = (static_cast<double>(lon[next]) - lon[i]) * scale;
    const double distance = dx * dx + dy * dy;
    if (distance > best) { best = distance; edge = i; }
  }
  if (best == 0) return false;
  const int a = edge;
  const int b = (edge + 1) % 4;
  const int c = (edge + 2) % 4;
  const int d = (edge + 3) % 4;
  feature->lat_a = static_cast<int32_t>((static_cast<int64_t>(lat[a]) + lat[d]) / 2);
  feature->lon_a = static_cast<int32_t>((static_cast<int64_t>(lon[a]) + lon[d]) / 2);
  feature->lat_b = static_cast<int32_t>((static_cast<int64_t>(lat[b]) + lat[c]) / 2);
  feature->lon_b = static_cast<int32_t>((static_cast<int64_t>(lon[b]) + lon[c]) / 2);
  return feature->lat_a != feature->lat_b || feature->lon_a != feature->lon_b;
}

inline bool airportFeature(JsonObjectConst row, Feature* feature) {
  const JsonObjectConst attributes = row["attributes"].as<JsonObjectConst>();
  const JsonObjectConst geometry = row["geometry"].as<JsonObjectConst>();
  if (!uuid(attributes["GLOBAL_ID"] | "", feature->id) ||
      !geometry["x"].is<double>() || !geometry["y"].is<double>()) return false;
  const double lon = geometry["x"].as<double>();
  const double lat = geometry["y"].as<double>();
  if (lat < -90 || lat > 90 || lon < -180 || lon > 180) return false;
  feature->lat_a = static_cast<int32_t>(lround(lat * 1e7));
  feature->lon_a = static_cast<int32_t>(lround(lon * 1e7));
  feature->category = airportCategory(attributes);
  identifier(attributes["ICAO_ID"] | "", attributes["IDENT"] | "",
             feature->ident, sizeof(feature->ident));
  feature->pending = true;
  return true;
}

inline bool runwayFeature(JsonObjectConst row, Feature* feature) {
  const JsonObjectConst attributes = row["attributes"].as<JsonObjectConst>();
  if (!uuid(attributes["GLOBAL_ID"] | "", feature->id) ||
      !uuid(attributes["AIRPORT_ID"] | "", feature->airport_id)) return false;
  feature->runway = true;
  feature->surface = runwaySurface(attributes["COMP_CODE"] | "");
  feature->has_geometry =
      runwayEndpoints(row["geometry"]["rings"][0].as<JsonArrayConst>(), feature);
  return true;
}

}  // namespace services::nearby_airports::detail
