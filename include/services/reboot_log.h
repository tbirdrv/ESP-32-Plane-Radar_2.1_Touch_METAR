#pragma once

#include <ArduinoJson.h>
#include <esp_core_dump.h>
#include <esp_system.h>

namespace services::reboot_log {

const char* resetReasonName(esp_reset_reason_t reason);
void recordBoot();
void updateHeartbeat();
void setPhase(const char* phase);
void notePlannedRestart(const char* reason);
void writeCoreDumpSummary(JsonObject target, const esp_core_dump_summary_t& summary);
void writeStackJson(JsonObject target);
void writeLogJson(JsonArray target);

}  // namespace services::reboot_log