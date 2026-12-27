#pragma once

namespace services::nearby_airports::detail {

inline unsigned long retryDelayMs(unsigned int failures) {
  if (failures <= 1) return 15000UL;
  if (failures == 2) return 30000UL;
  return 60000UL;
}

template <typename Fetch, typename Commit>
bool ensureCoverage(int cached_range, int requested_range, Fetch fetch, Commit commit) {
  if (cached_range >= requested_range) return true;
  return fetch(false, cached_range) && fetch(true, cached_range) && commit();
}

}  // namespace services::nearby_airports::detail
