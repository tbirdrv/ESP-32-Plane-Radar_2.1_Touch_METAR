#pragma once

#include <cstdint>

namespace services::reboot_log::detail {

struct HealthSnapshot {
  uint32_t version;
  uint32_t sample_uptime_sec;
  uint32_t free_heap;
  uint32_t min_free_heap;
  uint32_t internal_free_heap;
  uint32_t internal_min_free_heap;
  uint32_t internal_largest_block;
  int32_t wifi_status;
  int32_t wifi_rssi;
  uint32_t loop_stack_hwm_bytes;
  uint32_t adsb_stack_hwm_bytes;
  uint32_t runway_stack_hwm_bytes;
  uint32_t metar_stack_hwm_bytes;
  uint32_t metar_fetch_stack_hwm_bytes;
};

struct HealthSnapshotV1 {
  uint32_t version;
  uint32_t sample_uptime_sec;
  uint32_t free_heap;
  uint32_t min_free_heap;
  uint32_t internal_free_heap;
  uint32_t internal_min_free_heap;
  uint32_t internal_largest_block;
  int32_t wifi_status;
  int32_t wifi_rssi;
  uint32_t loop_stack_hwm_bytes;
  uint32_t adsb_stack_hwm_bytes;
  uint32_t runway_stack_hwm_bytes;
  uint32_t metar_stack_hwm_bytes;
};

constexpr uint32_t kHealthSnapshotVersion = 3;

inline bool normalizeHealthSnapshot(HealthSnapshot& health) {
  if (health.version == 1 || health.version == 2) {
    health.loop_stack_hwm_bytes /= 4;
    health.adsb_stack_hwm_bytes /= 4;
    health.runway_stack_hwm_bytes /= 4;
    health.metar_stack_hwm_bytes /= 4;
    health.metar_fetch_stack_hwm_bytes /= 4;
    health.version = kHealthSnapshotVersion;
  }
  return health.version == kHealthSnapshotVersion;
}

}  // namespace services::reboot_log::detail
