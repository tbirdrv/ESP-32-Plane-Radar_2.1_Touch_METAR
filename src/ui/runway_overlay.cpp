#include "ui/runway_overlay.h"
#include "ui/airport_label_layout.h"

#include <lgfx/v1/lgfx_fonts.hpp>

#include <cmath>
#include <cstdlib>
#include <cstring>

#include "data/large_airports.h"
#include "hardware/display_font.h"
#include "services/nearby_airports.h"
#include "services/radar_location.h"
#include "ui/radar_range.h"
#include "ui/radar_theme.h"

namespace ui::runway {
namespace {

constexpr float kKmPerDeg = 111.0f;
constexpr size_t kMaxAirportLabels = 32;
constexpr size_t kMaxPlacedLabels = 128;
constexpr size_t kMaxRunwaySegments = 512;
LabelRect s_placed_labels[kMaxPlacedLabels];
size_t s_placed_label_count = 0;
LabelSegment s_runway_segments[kMaxRunwaySegments];
size_t s_runway_segment_count = 0;
bool s_runway_segments_overflow = false;

bool s_in_range[data::large_airports::kAirportCount];
bool s_label_pending[data::large_airports::kAirportCount];

bool s_runway_label_ready = false;
bool s_runway_label_use_vlw = false;
float s_runway_label_vlw_size = 0.38f;
const lgfx::GFXfont* s_runway_label_gfx = &fonts::FreeSans9pt7b;

int measureVlwHeight(lgfx::LGFXBase& gfx, float size) {
  gfx.setTextSize(size);
  return gfx.fontHeight();
}

float findVlwSizeForHeight(lgfx::LGFXBase& gfx, int target_px) {
  float lo = 0.2f;
  float hi = 1.2f;
  for (int i = 0; i < 14; ++i) {
    const float mid = (lo + hi) * 0.5f;
    if (measureVlwHeight(gfx, mid) < target_px) {
      lo = mid;
    } else {
      hi = mid;
    }
  }
  return hi;
}

void initRunwayLabelStyle(lgfx::LGFXBase& gfx) {
  if (s_runway_label_ready) {
    return;
  }

  const int target = radar::kRunwayLabelHeightPx;
  if (displayFontIsSmooth()) {
    s_runway_label_use_vlw = true;
    s_runway_label_vlw_size = findVlwSizeForHeight(gfx, target);
  } else {
    s_runway_label_gfx = &fonts::FreeSans9pt7b;
    s_runway_label_use_vlw = false;
  }
  s_runway_label_ready = true;
}

void applyRunwayLabelStyle(lgfx::LGFXBase& gfx) {
  if (s_runway_label_use_vlw) {
    displayFontSetSmoothSize(gfx, s_runway_label_vlw_size);
  } else {
    displayFontSetBitmap(gfx, s_runway_label_gfx);
  }
}

float e7ToDeg(int32_t e7) { return static_cast<float>(e7) * 1e-7f; }

void offsetKmFromCenter(float lat, float lon, float* dx_km, float* dy_km,
                        float* dist_km) {
  double center_lat = 0.0;
  double center_lon = 0.0;
  services::location::displayPosition(&center_lat, &center_lon);
  *dx_km =
      static_cast<float>(lon - center_lon) * kKmPerDeg;
  *dy_km =
      static_cast<float>(lat - center_lat) * kKmPerDeg;
  *dist_km = sqrtf((*dx_km) * (*dx_km) + (*dy_km) * (*dy_km));
}

void latLonToScreen(float lat, float lon, int* out_x, int* out_y) {
  const float outer_km = radar::rangeCurrent().outer_km;
  const float px_per_km =
      static_cast<float>(radar::kGridOuterRadius) / outer_km;

  float dx_km = 0.0f;
  float dy_km = 0.0f;
  float dist_km = 0.0f;
  offsetKmFromCenter(lat, lon, &dx_km, &dy_km, &dist_km);

  *out_x = radar::kCenterX + static_cast<int>(lroundf(dx_km * px_per_km));
  *out_y = radar::kCenterY - static_cast<int>(lroundf(dy_km * px_per_km));
}

int distSqFromCenter(int x, int y) {
  const int dx = x - radar::kCenterX;
  const int dy = y - radar::kCenterY;
  return dx * dx + dy * dy;
}

void rememberRunway(int x0, int y0, int x1, int y1, void*) {
  if (s_runway_segment_count == kMaxRunwaySegments) {
    s_runway_segments_overflow = true;
    return;
  }
  s_runway_segments[s_runway_segment_count++] = {x0, y0, x1, y1};
}

void clipPointToOuterRing(int x0, int y0, int* x1, int* y1) {
  const int max_r = radar::kGridOuterRadius;
  const int max_r_sq = max_r * max_r;
  if (distSqFromCenter(*x1, *y1) <= max_r_sq) {
    return;
  }

  const int dx = *x1 - x0;
  const int dy = *y1 - y0;
  float t = 1.0f;
  for (int step = 0; step < 20; ++step) {
    const int px = x0 + static_cast<int>(lroundf(dx * t));
    const int py = y0 + static_cast<int>(lroundf(dy * t));
    if (distSqFromCenter(px, py) <= max_r_sq) {
      *x1 = px;
      *y1 = py;
      return;
    }
    t -= 0.05f;
    if (t <= 0.0f) {
      *x1 = x0;
      *y1 = y0;
      return;
    }
  }
}

bool segmentIntersectsDisc(int x0, int y0, int x1, int y1) {
  const int cx = radar::kCenterX;
  const int cy = radar::kCenterY;
  const int r = radar::kGridOuterRadius;
  const int r_sq = r * r;

  if (distSqFromCenter(x0, y0) <= r_sq || distSqFromCenter(x1, y1) <= r_sq) {
    return true;
  }

  const double dx = static_cast<double>(x1) - x0;
  const double dy = static_cast<double>(y1) - y0;
  const double fx = static_cast<double>(x0) - cx;
  const double fy = static_cast<double>(y0) - cy;
  const double a = dx * dx + dy * dy;
  if (a == 0) {
    return false;
  }
  const double b = 2 * (fx * dx + fy * dy);
  const double c = fx * fx + fy * fy - r_sq;
  const double disc = b * b - 4 * a * c;
  if (disc < 0) {
    return false;
  }
  const double root = sqrt(disc);
  const double inv2a = 1.0 / (2.0 * a);
  const double t0 = (-b - root) * inv2a;
  const double t1 = (-b + root) * inv2a;
  return (t0 >= 0.0f && t0 <= 1.0f) || (t1 >= 0.0f && t1 <= 1.0f);
}

bool drawRunwayLine(lgfx::LGFXBase& gfx, int32_t lat_a, int32_t lon_a,
                    int32_t lat_b, int32_t lon_b) {
  int x0 = 0;
  int y0 = 0;
  int x1 = 0;
  int y1 = 0;
  latLonToScreen(e7ToDeg(lat_a), e7ToDeg(lon_a), &x0, &y0);
  latLonToScreen(e7ToDeg(lat_b), e7ToDeg(lon_b), &x1, &y1);

  if (!segmentIntersectsDisc(x0, y0, x1, y1)) {
    return false;
  }

  clipPointToOuterRing(x0, y0, &x1, &y1);
  clipPointToOuterRing(x1, y1, &x0, &y0);

  gfx.drawWideLine(x0, y0, x1, y1, radar::kRunwayLineHalfWidth,
                   radar::kColorRunway);
  rememberRunway(x0, y0, x1, y1, nullptr);
  return true;
}

void clipPointOntoOuterRing(int* x, int* y) {
  const int cx = radar::kCenterX;
  const int cy = radar::kCenterY;
  const int r = radar::kGridOuterRadius;
  const int dx = *x - cx;
  const int dy = *y - cy;
  const int d_sq = dx * dx + dy * dy;
  const int r_sq = r * r;
  if (d_sq <= r_sq || d_sq == 0) {
    return;
  }
  const float scale = static_cast<float>(r) / sqrtf(static_cast<float>(d_sq));
  *x = cx + static_cast<int>(lroundf(static_cast<float>(dx) * scale));
  *y = cy + static_cast<int>(lroundf(static_cast<float>(dy) * scale));
}

void drawAirportLabel(lgfx::LGFXBase& gfx, const char* ident,
                      int32_t lat, int32_t lon) {
  int ax = 0;
  int ay = 0;
  latLonToScreen(e7ToDeg(lat), e7ToDeg(lon), &ax, &ay);
  const auto center = services::location::displayCenter();
  float dx = 0.0f;
  float dy = 0.0f;
  float distance = 0.0f;
  offsetKmFromCenter(e7ToDeg(lat), e7ToDeg(lon), &dx, &dy, &distance);
  if (center.name[0] != '\0' && strcmp(center.name, ident) == 0 && distance < 3.0f)
    return;
  clipPointOntoOuterRing(&ax, &ay);

  if (s_placed_label_count == kMaxPlacedLabels || s_runway_segments_overflow) return;
  LabelRect label{};
  if (!placeAirportLabel(ax, ay, gfx.textWidth(ident) + 4, gfx.fontHeight() + 2,
                         radar::kCenterX, radar::kCenterY, radar::kCenterX - 2,
                         s_placed_labels, s_placed_label_count, &label,
                         s_runway_segments, s_runway_segment_count)) return;
  s_placed_labels[s_placed_label_count++] = label;
  gfx.fillRect(label.x, label.y, label.width, label.height, radar::kColorBackground);
  gfx.setTextDatum(textdatum_t::top_left);
  gfx.setTextColor(radar::kColorRunwayLabel, radar::kColorBackground);
  gfx.drawString(ident, label.x + 2, label.y + 1);
}

struct NearbyDrawContext {
  lgfx::LGFXBase* gfx;
  bool labels;
};

void drawNearbyFeature(const services::nearby_airports::Feature& feature,
                       void* context) {
  auto& state = *static_cast<NearbyDrawContext*>(context);
  if (feature.category & ~radar::airportCategoryMask()) return;
  if (feature.runway) {
    if (!state.labels && feature.has_geometry) {
      drawRunwayLine(*state.gfx, feature.lat_a, feature.lon_a,
                     feature.lat_b, feature.lon_b);
    }
    return;
  }
  if (!state.labels) return;
  int x = 0;
  int y = 0;
  latLonToScreen(e7ToDeg(feature.lat_a), e7ToDeg(feature.lon_a), &x, &y);
  if (distSqFromCenter(x, y) > radar::kGridOuterRadius * radar::kGridOuterRadius) return;
  if (feature.ident[0] == '\0') {
    state.gfx->fillCircle(x, y, 2, radar::kColorRunway);
    return;
  }
  drawAirportLabel(*state.gfx, feature.ident, feature.lat_a, feature.lon_a);
}

bool isUsAirportIdent(const char* ident) {
  return ident[0] == 'K' ||
         (ident[0] == 'P' && (ident[1] == 'A' || ident[1] == 'H' || ident[1] == 'G')) ||
         (ident[0] == 'T' && ident[1] == 'J');
}

}  // namespace

void drawLargeAirportRunways(lgfx::LGFXBase& gfx, const LabelRect* center_label) {
  if (!radar::showRunways()) {
    return;
  }
  displayFontEnsureLoaded(gfx);
  s_placed_label_count = 0;
  s_runway_segment_count = 0;
  s_runway_segments_overflow = false;
  if (center_label != nullptr) s_placed_labels[s_placed_label_count++] = *center_label;
  const float radius_km = radar::fetchRadiusKm();

  uint16_t label_airports[kMaxAirportLabels];
  size_t label_count = 0;

  for (size_t i = 0; i < data::large_airports::kAirportCount; ++i) {
    s_in_range[i] = false;
    s_label_pending[i] = false;
  }

  for (size_t i = 0; services::location::displayOverrideActive() &&
                     i < data::large_airports::kRunwayCount; ++i) {
    const auto& rw = data::large_airports::kRunways[i];
    const uint16_t ap_idx = rw.airport_idx;
    if (!isUsAirportIdent(data::large_airports::kAirports[ap_idx].ident)) continue;
    if (!s_in_range[ap_idx]) {
      const auto& ap = data::large_airports::kAirports[ap_idx];
      float dx_km = 0.0f;
      float dy_km = 0.0f;
      float dist_km = 0.0f;
      offsetKmFromCenter(e7ToDeg(ap.lat_e7), e7ToDeg(ap.lon_e7), &dx_km, &dy_km,
                         &dist_km);
      s_in_range[ap_idx] = (dist_km <= radius_km);
    }
    if (!s_in_range[ap_idx]) {
      continue;
    }
    if (!drawRunwayLine(gfx, rw.le_lat_e7, rw.le_lon_e7, rw.he_lat_e7, rw.he_lon_e7)) {
      continue;
    }
    if (!s_label_pending[ap_idx] && label_count < kMaxAirportLabels) {
      s_label_pending[ap_idx] = true;
      label_airports[label_count++] = ap_idx;
    }
  }

  NearbyDrawContext nearby{&gfx, false};
  services::nearby_airports::visit(drawNearbyFeature, &nearby);
  initRunwayLabelStyle(gfx);
  applyRunwayLabelStyle(gfx);
  for (size_t i = 0; i < label_count; ++i) {
    const auto& airport = data::large_airports::kAirports[label_airports[i]];
    drawAirportLabel(gfx, airport.ident, airport.lat_e7, airport.lon_e7);
  }
  nearby.labels = true;
  services::nearby_airports::visit(drawNearbyFeature, &nearby);
}

}  // namespace ui::runway
