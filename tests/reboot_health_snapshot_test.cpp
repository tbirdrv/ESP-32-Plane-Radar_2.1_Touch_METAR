#include <cassert>

#include "services/reboot_health_json.h"

using namespace services::reboot_log::detail;

int main() {
  HealthSnapshot legacy{};
  legacy.version = 2;
  legacy.internal_free_heap = 93072;
  legacy.loop_stack_hwm_bytes = 2028;
  legacy.adsb_stack_hwm_bytes = 11544;
  legacy.runway_stack_hwm_bytes = 10936;
  legacy.metar_stack_hwm_bytes = 0;
  legacy.metar_fetch_stack_hwm_bytes = 18632;
  assert(normalizeHealthSnapshot(legacy));
  assert(legacy.version == 3 && legacy.internal_free_heap == 93072);
  assert(legacy.loop_stack_hwm_bytes == 507);
  assert(legacy.adsb_stack_hwm_bytes == 2886);
  assert(legacy.runway_stack_hwm_bytes == 2734);
  assert(legacy.metar_stack_hwm_bytes == 0);
  assert(legacy.metar_fetch_stack_hwm_bytes == 4658);
  assert(normalizeHealthSnapshot(legacy));
  assert(legacy.loop_stack_hwm_bytes == 507);

  HealthSnapshot v1{};
  v1.version = 1;
  v1.loop_stack_hwm_bytes = 1600;
  assert(normalizeHealthSnapshot(v1));
  assert(v1.loop_stack_hwm_bytes == 400 && v1.metar_fetch_stack_hwm_bytes == 0);

  HealthSnapshot unknown{};
  unknown.version = 4;
  assert(!normalizeHealthSnapshot(unknown));

  JsonDocument old_log;
  assert(!deserializeJson(old_log, R"({"loop_stack_hwm_bytes":2028,"metar_stack_hwm_bytes":0,"internal_free_heap":93072})"));
  normalizeRebootHealthJson(old_log.as<JsonObject>());
  assert(old_log["loop_stack_hwm_bytes"].as<uint32_t>() == 507);
  assert(old_log["metar_stack_hwm_bytes"].as<uint32_t>() == 0);
  assert(old_log["internal_free_heap"].as<uint32_t>() == 93072);
  assert(old_log["adsb_stack_hwm_bytes"].isNull());
  normalizeRebootHealthJson(old_log.as<JsonObject>());
  assert(old_log["loop_stack_hwm_bytes"].as<uint32_t>() == 507);

  JsonDocument new_log;
  assert(!deserializeJson(new_log, R"({"stack_hwm_bytes_version":3,"loop_stack_hwm_bytes":507})"));
  normalizeRebootHealthJson(new_log.as<JsonObject>());
  assert(new_log["loop_stack_hwm_bytes"].as<uint32_t>() == 507);
}
