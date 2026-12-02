#include "services/reboot_log.h"

#include <Arduino.h>
#include <Preferences.h>
#include <WiFi.h>
#include <esp_core_dump.h>
#include <esp_heap_caps.h>
#include <freertos/task.h>
#include <time.h>

#include <vector>

#include "config.h"
#include "services/persistent_storage.h"
#include "services/time_sync.h"

namespace services::reboot_log {
namespace {

constexpr char kPrefsNamespace[] = "plane_radar";
constexpr char kLogPath[] = "/reboot_log.jsonl";
constexpr char kHealthKey[] = "last_health";
constexpr size_t kMaxLogEntries = 40;
constexpr uint32_t kHeartbeatIntervalMs = 10UL * 60UL * 1000UL;
constexpr uint32_t kEarlyHeartbeatIntervalMs = 10UL * 1000UL;
constexpr uint32_t kWarmupHeartbeatIntervalMs = 60UL * 1000UL;
constexpr uint32_t kEarlyHeartbeatWindowMs = 5UL * 60UL * 1000UL;
constexpr uint32_t kWarmupHeartbeatWindowMs = 30UL * 60UL * 1000UL;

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

constexpr uint32_t kHealthSnapshotVersion = 2;
uint32_t s_last_heartbeat_ms = 0;
uint32_t s_boot_seq = 0;
bool s_boot_time_recorded = false;
String s_current_phase;

uint32_t uptimeSec() {
  return static_cast<uint32_t>(millis() / 1000UL);
}

uint32_t unixTimeOrZero() {
  if (!timeSync_isSynced()) {
    return 0;
  }
  return static_cast<uint32_t>(timeSync_getUnixTime());
}

uint32_t stackHighWaterBytes(TaskHandle_t task) {
  if (task == nullptr) {
    return 0;
  }
  return static_cast<uint32_t>(uxTaskGetStackHighWaterMark(task)) *
         sizeof(StackType_t);
}

HealthSnapshot captureHealthSnapshot() {
  const bool wifi_connected = WiFi.status() == WL_CONNECTED;
  HealthSnapshot snapshot = {};
  snapshot.version = kHealthSnapshotVersion;
  snapshot.sample_uptime_sec = uptimeSec();
  snapshot.free_heap = ESP.getFreeHeap();
  snapshot.min_free_heap = ESP.getMinFreeHeap();
  snapshot.internal_free_heap =
      heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  snapshot.internal_min_free_heap =
      heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  snapshot.internal_largest_block =
      heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  snapshot.wifi_status = static_cast<int32_t>(WiFi.status());
  snapshot.wifi_rssi = wifi_connected ? WiFi.RSSI() : -127;
  snapshot.loop_stack_hwm_bytes = stackHighWaterBytes(xTaskGetHandle("loopTask"));
  snapshot.adsb_stack_hwm_bytes = stackHighWaterBytes(xTaskGetHandle("adsbFetch"));
  snapshot.runway_stack_hwm_bytes = stackHighWaterBytes(xTaskGetHandle("runwayCache"));
  snapshot.metar_stack_hwm_bytes = stackHighWaterBytes(xTaskGetHandle("metar_brief"));
  snapshot.metar_fetch_stack_hwm_bytes =
      stackHighWaterBytes(xTaskGetHandle("metar_fetch"));
  return snapshot;
}

void writeHeartbeatNow(Preferences& prefs) {
  prefs.putULong("last_seen_up", uptimeSec());
  prefs.putULong("last_seen_time", unixTimeOrZero());
  const HealthSnapshot health = captureHealthSnapshot();
  if (prefs.putBytes(kHealthKey, &health, sizeof(health)) != sizeof(health)) {
    PR_SERIAL.println("[RebootLog] Failed to save health snapshot");
  }
}

bool readHealthSnapshot(Preferences& prefs, HealthSnapshot* health) {
  if (health == nullptr) {
    return false;
  }
  const size_t stored_length = prefs.getBytesLength(kHealthKey);
  if (stored_length == sizeof(*health)) {
    return prefs.getBytes(kHealthKey, health, sizeof(*health)) == sizeof(*health) &&
           health->version == kHealthSnapshotVersion;
  }
  if (stored_length != sizeof(HealthSnapshotV1)) {
    return false;
  }
  HealthSnapshotV1 previous = {};
  if (prefs.getBytes(kHealthKey, &previous, sizeof(previous)) !=
          sizeof(previous) ||
      previous.version != 1) {
    return false;
  }
  health->version = kHealthSnapshotVersion;
  health->sample_uptime_sec = previous.sample_uptime_sec;
  health->free_heap = previous.free_heap;
  health->min_free_heap = previous.min_free_heap;
  health->internal_free_heap = previous.internal_free_heap;
  health->internal_min_free_heap = previous.internal_min_free_heap;
  health->internal_largest_block = previous.internal_largest_block;
  health->wifi_status = previous.wifi_status;
  health->wifi_rssi = previous.wifi_rssi;
  health->loop_stack_hwm_bytes = previous.loop_stack_hwm_bytes;
  health->adsb_stack_hwm_bytes = previous.adsb_stack_hwm_bytes;
  health->runway_stack_hwm_bytes = previous.runway_stack_hwm_bytes;
  health->metar_stack_hwm_bytes = previous.metar_stack_hwm_bytes;
  health->metar_fetch_stack_hwm_bytes = 0;
  return true;
}

void writeHealthJson(JsonObject target, const HealthSnapshot& health) {
  target["sample_uptime_sec"] = health.sample_uptime_sec;
  target["free_heap"] = health.free_heap;
  target["min_free_heap"] = health.min_free_heap;
  target["internal_free_heap"] = health.internal_free_heap;
  target["internal_min_free_heap"] = health.internal_min_free_heap;
  target["internal_largest_block"] = health.internal_largest_block;
  target["wifi_status"] = health.wifi_status;
  target["wifi_rssi"] = health.wifi_rssi;
  target["loop_stack_hwm_bytes"] = health.loop_stack_hwm_bytes;
  target["adsb_stack_hwm_bytes"] = health.adsb_stack_hwm_bytes;
  target["runway_stack_hwm_bytes"] = health.runway_stack_hwm_bytes;
  target["metar_stack_hwm_bytes"] = health.metar_stack_hwm_bytes;
  target["metar_fetch_stack_hwm_bytes"] =
      health.metar_fetch_stack_hwm_bytes;
}

void writeCoreDumpJson(JsonObject target, const esp_core_dump_summary_t& summary) {
  target["task"] = summary.exc_task;

  char pc[11];
  snprintf(pc, sizeof(pc), "0x%08lx", static_cast<unsigned long>(summary.exc_pc));
  target["pc"] = pc;
  char elf_sha256[APP_ELF_SHA256_SZ] = {};
  strlcpy(elf_sha256, reinterpret_cast<const char*>(summary.app_elf_sha256),
          sizeof(elf_sha256));
  target["elf_sha256"] = elf_sha256;
  target["exception_cause"] = summary.ex_info.exc_cause;
  target["exception_vaddr"] = summary.ex_info.exc_vaddr;
  target["backtrace_corrupted"] = summary.exc_bt_info.corrupted;

  JsonArray backtrace = target["backtrace"].to<JsonArray>();
  const uint32_t depth =
      summary.exc_bt_info.depth < 16 ? summary.exc_bt_info.depth : 16;
  for (uint32_t i = 0; i < depth; ++i) {
    char address[11];
    snprintf(address, sizeof(address), "0x%08lx",
             static_cast<unsigned long>(summary.exc_bt_info.bt[i]));
    backtrace.add(address);
  }
}

uint32_t heartbeatIntervalMs() {
  const uint32_t now_ms = millis();
  if (now_ms < kEarlyHeartbeatWindowMs) {
    return kEarlyHeartbeatIntervalMs;
  }
  if (now_ms < kWarmupHeartbeatWindowMs) {
    return kWarmupHeartbeatIntervalMs;
  }
  return kHeartbeatIntervalMs;
}

void notePlannedRestartIfEmpty(const char* reason) {
  Preferences prefs;
  if (!prefs.begin(kPrefsNamespace, false)) {
    return;
  }
  if (prefs.getString("planned_restart", "").length() == 0) {
    prefs.putString("planned_restart", reason != nullptr ? reason : "planned_restart");
    prefs.putULong("planned_uptime", uptimeSec());
    prefs.putULong("planned_time", unixTimeOrZero());
  }
  writeHeartbeatNow(prefs);
  prefs.end();
}

void shutdownHandler() {
  notePlannedRestartIfEmpty("esp_restart");
}

void copyLogLines(std::vector<String>& lines) {
  services::PersistentStorageLock lock;
  if (!persistentStorageBegin()) {
    return;
  }

  File file = persistentStorage().open(kLogPath, "r");
  if (!file) {
    return;
  }

  while (file.available()) {
    String line = file.readStringUntil('\n');
    line.trim();
    if (line.length() == 0) {
      continue;
    }
    lines.push_back(line);
    while (lines.size() >= kMaxLogEntries) {
      lines.erase(lines.begin());
    }
  }
  file.close();
}

void writeLogLines(const std::vector<String>& lines) {
  services::PersistentStorageLock lock;
  if (!persistentStorageBegin()) {
    return;
  }

  File file = persistentStorage().open(kLogPath, "w");
  if (!file) {
    return;
  }

  for (const String& line : lines) {
    file.println(line);
  }
  file.close();
}

void updateBootEntryTime(uint32_t reboot_count, uint32_t synced_time) {
  if (reboot_count == 0 || synced_time == 0) {
    return;
  }

  std::vector<String> lines;
  copyLogLines(lines);
  bool changed = false;

  for (String& line : lines) {
    JsonDocument entry;
    if (deserializeJson(entry, line) != DeserializationError::Ok) {
      continue;
    }
    if (entry["seq"].as<uint32_t>() != reboot_count) {
      continue;
    }
    if (entry["time"].as<uint32_t>() != 0) {
      continue;
    }
    entry["time"] = synced_time;
    entry["time_source"] = "ntp_after_boot";
    line = "";
    serializeJson(entry, line);
    changed = true;
    break;
  }

  if (changed) {
    writeLogLines(lines);
  }
}

void appendLogEntry(uint32_t reboot_count, const char* reason, int reset_code,
                    const String& planned_reason, uint32_t planned_uptime_sec,
                    uint32_t planned_time, uint32_t previous_uptime_sec,
                    uint32_t previous_seen_time, const String& previous_phase,
                    uint32_t previous_phase_uptime_sec,
                    uint32_t previous_phase_time, uint32_t previous_phase_heap,
                    const String& previous_running_version,
                    const HealthSnapshot* previous_health,
                    const esp_core_dump_summary_t* core_dump_summary) {
  std::vector<String> lines;
  copyLogLines(lines);

  JsonDocument entry;
  entry["seq"] = reboot_count;
  entry["time"] = unixTimeOrZero();
  entry["time_source"] = timeSync_isSynced() ? "ntp_at_boot" : "pending_ntp";
  entry["reason"] = reason;
  entry["reset_code"] = reset_code;
  entry["planned"] = planned_reason.length() > 0;
  if (planned_reason.length() > 0) {
    entry["planned_reason"] = planned_reason;
    entry["planned_uptime_sec"] = planned_uptime_sec;
    entry["planned_time"] = planned_time;
  }
  entry["previous_uptime_sec"] = previous_uptime_sec;
  entry["previous_seen_time"] = previous_seen_time;
  if (previous_phase.length() > 0) {
    entry["previous_phase"] = previous_phase;
    entry["previous_phase_uptime_sec"] = previous_phase_uptime_sec;
    entry["previous_phase_time"] = previous_phase_time;
    entry["previous_phase_heap"] = previous_phase_heap;
  }
  if (previous_health != nullptr) {
    writeHealthJson(entry["previous_health"].to<JsonObject>(), *previous_health);
  }
  if (core_dump_summary != nullptr) {
    writeCoreDumpJson(entry["panic_dump"].to<JsonObject>(), *core_dump_summary);
  }
  entry["free_heap"] = ESP.getFreeHeap();
  entry["min_free_heap"] = ESP.getMinFreeHeap();
  entry["version"] = PLANE_RADAR_VERSION;
  if (previous_running_version.length() > 0) {
    entry["previous_running_version"] = previous_running_version;
  }

  String line;
  serializeJson(entry, line);
  lines.push_back(line);
  while (lines.size() > kMaxLogEntries) {
    lines.erase(lines.begin());
  }
  writeLogLines(lines);
}

}  // namespace

void writeCoreDumpSummary(JsonObject target, const esp_core_dump_summary_t& summary) {
  writeCoreDumpJson(target, summary);
}

const char* resetReasonName(esp_reset_reason_t reason) {
  switch (reason) {
    case ESP_RST_UNKNOWN: return "unknown";
    case ESP_RST_POWERON: return "power_on";
    case ESP_RST_EXT: return "external_pin";
    case ESP_RST_SW: return "software";
    case ESP_RST_PANIC: return "panic";
    case ESP_RST_INT_WDT: return "interrupt_watchdog";
    case ESP_RST_TASK_WDT: return "task_watchdog";
    case ESP_RST_WDT: return "other_watchdog";
    case ESP_RST_DEEPSLEEP: return "deep_sleep";
    case ESP_RST_BROWNOUT: return "brownout";
    case ESP_RST_SDIO: return "sdio";
    default: return "undefined";
  }
}

void recordBoot() {
  esp_register_shutdown_handler(shutdownHandler);

  const esp_reset_reason_t reset_reason = esp_reset_reason();
  const char* reason_str = resetReasonName(reset_reason);

  PR_SERIAL.printf("[SETUP] Reset reason: %s\n", reason_str);

  Preferences prefs;
  if (!prefs.begin(kPrefsNamespace, false)) {
    return;
  }

  const uint32_t reboot_count = prefs.getUInt("reboot_count", 0) + 1;
  const String planned_reason = prefs.getString("planned_restart", "");
  const uint32_t planned_uptime_sec = prefs.getULong("planned_uptime", 0);
  const uint32_t planned_time = prefs.getULong("planned_time", 0);
  const String previous_running_version = prefs.getString("run_version", "");
  const uint32_t previous_uptime_sec = prefs.getULong("last_seen_up", 0);
  const uint32_t previous_seen_time = prefs.getULong("last_seen_time", 0);
  const String previous_phase = prefs.getString("last_phase", "");
  const uint32_t previous_phase_uptime_sec = prefs.getULong("phase_uptime", 0);
  const uint32_t previous_phase_time = prefs.getULong("last_phase_time", 0);
  const uint32_t previous_phase_heap = prefs.getULong("last_phase_heap", 0);
  HealthSnapshot previous_health = {};
  const bool has_previous_health = readHealthSnapshot(prefs, &previous_health);

  prefs.putUInt("reboot_count", reboot_count);
  if (prefs.putString("run_version", PLANE_RADAR_VERSION) == 0) {
    PR_SERIAL.println("[RebootLog] Failed to save running firmware version");
  }
  prefs.putString("last_reset_rsn", reason_str);
  prefs.putULong("last_reset_time", unixTimeOrZero());
  prefs.putString("last_phase", "boot_start");
  prefs.putULong("phase_uptime", uptimeSec());
  prefs.putULong("last_phase_time", unixTimeOrZero());
  prefs.putULong("last_phase_heap", ESP.getFreeHeap());
  prefs.remove("planned_restart");
  prefs.remove("planned_uptime");
  prefs.remove("planned_time");
  writeHeartbeatNow(prefs);
  prefs.end();

  s_boot_seq = reboot_count;
  s_boot_time_recorded = timeSync_isSynced();
  s_current_phase = "boot_start";

  esp_core_dump_summary_t panic_summary = {};
  const bool panic_reset = reset_reason == ESP_RST_PANIC ||
                           reset_reason == ESP_RST_INT_WDT ||
                           reset_reason == ESP_RST_TASK_WDT;
  const esp_core_dump_summary_t* panic_summary_ptr = nullptr;
  if (panic_reset) {
    esp_err_t dump_error = esp_core_dump_image_check();
    if (dump_error == ESP_OK) {
      dump_error = esp_core_dump_get_summary(&panic_summary);
    }
    if (dump_error == ESP_OK) {
      panic_summary_ptr = &panic_summary;
    } else {
      PR_SERIAL.printf("[CoreDump] No valid panic dump summary: %s\n",
                       esp_err_to_name(dump_error));
    }
  }

  appendLogEntry(reboot_count, reason_str, static_cast<int>(reset_reason), planned_reason,
                 planned_uptime_sec, planned_time, previous_uptime_sec, previous_seen_time,
                 previous_phase, previous_phase_uptime_sec, previous_phase_time,
                 previous_phase_heap,
                 previous_running_version,
                 has_previous_health ? &previous_health : nullptr,
                 panic_summary_ptr);

  PR_SERIAL.printf("[SETUP] Reboot count: %u\n", reboot_count);
}

void updateHeartbeat() {
  const uint32_t now_ms = millis();
  const uint32_t synced_time = unixTimeOrZero();
  const bool needs_boot_time_backfill = !s_boot_time_recorded && synced_time != 0;
  if (!needs_boot_time_backfill && s_last_heartbeat_ms != 0 &&
      now_ms - s_last_heartbeat_ms < heartbeatIntervalMs()) {
    return;
  }
  s_last_heartbeat_ms = now_ms;

  Preferences prefs;
  if (!prefs.begin(kPrefsNamespace, false)) {
    return;
  }
  writeHeartbeatNow(prefs);
  prefs.end();

  if (needs_boot_time_backfill) {
    updateBootEntryTime(s_boot_seq, synced_time);
    s_boot_time_recorded = true;
  }
}

void setPhase(const char* phase) {
  if (phase == nullptr || phase[0] == '\0') {
    return;
  }
  if (s_current_phase == phase) {
    return;
  }

  Preferences prefs;
  if (!prefs.begin(kPrefsNamespace, false)) {
    return;
  }
  prefs.putString("last_phase", phase);
  prefs.putULong("phase_uptime", uptimeSec());
  prefs.putULong("last_phase_time", unixTimeOrZero());
  prefs.putULong("last_phase_heap", ESP.getFreeHeap());
  writeHeartbeatNow(prefs);
  prefs.end();

  s_current_phase = phase;
}

void notePlannedRestart(const char* reason) {
  notePlannedRestartIfEmpty(reason);
}

void writeLogJson(JsonArray target) {
  std::vector<String> lines;
  copyLogLines(lines);

  for (const String& line : lines) {
    JsonDocument entry;
    if (deserializeJson(entry, line) != DeserializationError::Ok) {
      continue;
    }
    target.add(entry.as<JsonObject>());
  }
}

}  // namespace services::reboot_log