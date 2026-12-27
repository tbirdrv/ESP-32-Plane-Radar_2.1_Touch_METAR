#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>

namespace services::nearby_airports::detail {

struct Bounds {
  double west;
  double south;
  double east;
  double north;
};

inline size_t appendWrappedBounds(Bounds* result, size_t count, Bounds rect) {
  if (rect.west >= 180) {
    rect.west -= 360;
    rect.east -= 360;
  } else if (rect.east <= -180) {
    rect.west += 360;
    rect.east += 360;
  }
  if (rect.west < -180) {
    result[count++] = {rect.west + 360, rect.south, 180, rect.north};
    rect.west = -180;
  }
  if (rect.east > 180) {
    result[count++] = {-180, rect.south, rect.east - 360, rect.north};
    rect.east = 180;
  }
  result[count++] = rect;
  return count;
}

// Up to eight rectangles cover the newly requested square, including the dateline.
inline size_t coverageBounds(double lat, double lon, double outer_km, double inner_km,
                             Bounds* out) {
  const double scale = std::max(0.01, cos(lat * 3.141592653589793 / 180.0));
  const double dy = outer_km / 111.0;
  const double dx = std::min(180.0, dy / scale);
  const double south = std::max(-90.0, lat - dy);
  const double north = std::min(90.0, lat + dy);
  if (inner_km <= 0) return appendWrappedBounds(out, 0, {lon - dx, south, lon + dx, north});
  const double inner_dy = inner_km / 111.0;
  const double inner_dx = std::min(180.0, inner_dy / scale);
  const double inner_south = std::max(-90.0, lat - inner_dy);
  const double inner_north = std::min(90.0, lat + inner_dy);
  size_t count = 0;
  if (inner_north < north)
    count = appendWrappedBounds(out, count, {lon - dx, inner_north, lon + dx, north});
  if (south < inner_south)
    count = appendWrappedBounds(out, count, {lon - dx, south, lon + dx, inner_south});
  if (inner_dx < dx) {
    count = appendWrappedBounds(out, count, {lon - dx, inner_south, lon - inner_dx, inner_north});
    count = appendWrappedBounds(out, count, {lon + inner_dx, inner_south, lon + dx, inner_north});
  }
  return count;
}

}  // namespace services::nearby_airports::detail
