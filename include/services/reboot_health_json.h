#pragma once

#include <ArduinoJson.h>

#include "services/reboot_health_snapshot.h"

namespace services::reboot_log::detail {

inline void normalizeRebootHealthJson(JsonObject health) {
  if (health.isNull() || !health["stack_hwm_bytes_version"].isNull()) {
    return;
  }
  const char* const fields[] = {
      "loop_stack_hwm_bytes", "adsb_stack_hwm_bytes",
      "runway_stack_hwm_bytes", "metar_stack_hwm_bytes",
      "metar_fetch_stack_hwm_bytes",
  };
  for (const char* field : fields) {
    if (health[field].is<uint32_t>()) {
      health[field] = health[field].as<uint32_t>() / 4;
    }
  }
  health["stack_hwm_bytes_version"] = kHealthSnapshotVersion;
}

}  // namespace services::reboot_log::detail
