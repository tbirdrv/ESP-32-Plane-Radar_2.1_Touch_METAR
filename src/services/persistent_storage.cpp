#include "services/persistent_storage.h"

#include <LittleFS.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

namespace services {
namespace {

fs::LittleFSFS s_data;
bool s_started = false;
SemaphoreHandle_t s_fs_mutex = xSemaphoreCreateRecursiveMutex();

bool copyFile(const char* path) {
  File source = LittleFS.open(path, "r");
  if (!source) return false;
  File destination = s_data.open(path, "w");
  if (!destination) {
    source.close();
    return false;
  }
  uint8_t buffer[512];
  while (source.available()) {
    const size_t count = source.read(buffer, sizeof(buffer));
    if (count == 0 || destination.write(buffer, count) != count) {
      source.close();
      destination.close();
      return false;
    }
  }
  source.close();
  destination.close();
  return true;
}

void migrateHistory() {
  File directory = LittleFS.open("/history");
  if (!directory || !directory.isDirectory()) {
    if (directory) directory.close();
    return;
  }
  s_data.mkdir("/history");
  for (File file = directory.openNextFile(); file; file = directory.openNextFile()) {
    if (!file.isDirectory()) copyFile(file.path());
    file.close();
  }
  directory.close();
}

void migrateFromPortalFs() {
  if (!LittleFS.begin(false)) return;
  if (!s_data.exists("/route_dd_cache.csv") && LittleFS.exists("/route_dd_cache.csv")) {
    copyFile("/route_dd_cache.csv");
  }
  migrateHistory();
  for (uint8_t slot = 0; slot < 10; ++slot) {
    char path[32];
    snprintf(path, sizeof(path), "/runway_slot_%u.bin", static_cast<unsigned>(slot));
    if (!s_data.exists(path) && LittleFS.exists(path)) copyFile(path);
  }
}

}  // namespace

fs::LittleFSFS& persistentStorage() { return s_data; }

bool persistentStorageBegin() {
  PersistentStorageLock lock;
  if (s_started) return true;
  // Unlike the web "spiffs" partition (pre-populated by uploadfs before boot),
  // nothing ever writes an initial filesystem image to "data" — it only comes
  // to life via LittleFS formatting itself on first mount. formatOnFail=true
  // only kicks in when the mount genuinely fails (e.g. blank/never-formatted
  // partition on a fresh device); it never touches an already-mounted, working
  // filesystem, so existing history/route-cache data is never at risk.
  if (!s_data.begin(true, "/data", 10, "data")) return false;
  s_started = true;
  migrateFromPortalFs();
  return true;
}

PersistentStorageLock::PersistentStorageLock() {
  if (s_fs_mutex != nullptr) {
    xSemaphoreTakeRecursive(s_fs_mutex, portMAX_DELAY);
  }
}

PersistentStorageLock::~PersistentStorageLock() {
  if (s_fs_mutex != nullptr) {
    xSemaphoreGiveRecursive(s_fs_mutex);
  }
}

}  // namespace services
