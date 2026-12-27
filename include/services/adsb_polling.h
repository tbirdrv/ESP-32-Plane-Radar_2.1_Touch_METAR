#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>

namespace services::adsb {

inline bool pollingAllowed(bool clock_only_mode, bool night_mode_active) {
  return !clock_only_mode && !night_mode_active;
}

struct TrafficSpeedSummary {
  size_t aircraft_count = 0;
  float max_speed_knots = 0.0f;
  bool has_unknown_speed = false;
};

inline void addTrafficSpeed(TrafficSpeedSummary& summary, float speed_knots,
                            bool speed_valid) {
  ++summary.aircraft_count;
  if (!speed_valid || !std::isfinite(speed_knots) || speed_knots < 0.0f) {
    summary.has_unknown_speed = true;
  } else if (speed_knots > summary.max_speed_knots) {
    summary.max_speed_knots = speed_knots;
  }
}

inline uint32_t speedAdaptiveFetchIntervalMs(const TrafficSpeedSummary& summary) {
  if (summary.aircraft_count == 0) return 10000;

  // Target 0.25 nautical miles of movement between polls, within the interval limits.
  constexpr float kMovementBudgetKnotsMs = 900000.0f;
  constexpr uint32_t kMinIntervalMs = 2000;
  constexpr uint32_t kMaxIntervalMs = 8000;
  constexpr uint32_t kUnknownSpeedIntervalMs = 5000;
  uint32_t interval = kMaxIntervalMs;
  if (summary.max_speed_knots >= kMovementBudgetKnotsMs / kMinIntervalMs) {
    interval = kMinIntervalMs;
  } else if (summary.max_speed_knots > kMovementBudgetKnotsMs / kMaxIntervalMs) {
    interval = static_cast<uint32_t>(kMovementBudgetKnotsMs / summary.max_speed_knots + 0.5f);
  }
  if (summary.has_unknown_speed && interval > kUnknownSpeedIntervalMs) {
    interval = kUnknownSpeedIntervalMs;
  }
  return interval;
}

}  // namespace services::adsb
