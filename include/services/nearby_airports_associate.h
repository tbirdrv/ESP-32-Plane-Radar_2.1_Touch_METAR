#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

#include "services/nearby_airports.h"

namespace services::nearby_airports::detail {

inline void associateRunways(Feature* features, size_t count) {
  for (size_t i = 0; i < count; ++i) {
    Feature& feature = features[i];
    feature.airport_index = UINT16_MAX;
    if (feature.runway) feature.category = kUnknownAccess | kUnknownSurface;
    else {
      feature.category &= static_cast<uint8_t>(~(kTurfOnly | kUnknownSurface));
      if (feature.ident[0] != '\0') feature.category &= static_cast<uint8_t>(~kUnknownAccess);
    }
  }
  for (size_t i = 0; i < count; ++i) {
    Feature& runway = features[i];
    if (!runway.runway) continue;
    for (size_t j = 0; j < count; ++j) {
      if (!features[j].runway && memcmp(runway.airport_id, features[j].id, 16) == 0) {
        runway.airport_index = static_cast<uint16_t>(j);
        break;
      }
    }
  }
  for (size_t i = 0; i < count; ++i) {
    Feature& airport = features[i];
    if (airport.runway || (airport.category & (kHeliport | kSeaplane))) continue;
    bool grass = false;
    bool unknown = false;
    bool other = false;
    for (size_t j = 0; j < count; ++j) {
      const Feature& runway = features[j];
      if (!runway.runway || runway.airport_index != i) continue;
      if (runway.surface == 1) grass = true;
      else if (runway.surface == 2) other = true;
      else unknown = true;
    }
    if (grass && !unknown && !other) airport.category |= kTurfOnly;
    else if (!other) airport.category |= kUnknownSurface;
  }
  for (size_t i = 0; i < count; ++i) {
    Feature& runway = features[i];
    if (runway.runway && runway.airport_index != UINT16_MAX)
      runway.category = features[runway.airport_index].category;
  }
}

}  // namespace services::nearby_airports::detail
