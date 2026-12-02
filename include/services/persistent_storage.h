#pragma once

#include <LittleFS.h>

namespace services {

/** LittleFS volume reserved for collected data and preserved across portal updates. */
fs::LittleFSFS& persistentStorage();
bool persistentStorageBegin();

/**
 * Serializes LittleFS operations and outbound TLS socket lifetimes. The ESP32
 * VFS shares file descriptors across both tasks, so concurrent LittleFS access
 * and TLS socket teardown can corrupt LittleFS's open-file list. Safe to nest.
 */
class PersistentStorageLock {
 public:
  PersistentStorageLock();
  ~PersistentStorageLock();
  PersistentStorageLock(const PersistentStorageLock&) = delete;
  PersistentStorageLock& operator=(const PersistentStorageLock&) = delete;
};

}  // namespace services
