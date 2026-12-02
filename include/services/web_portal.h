#pragma once

#include <cstddef>

namespace services::web {

struct OtaUpdateStatus {
  char current_version[32];
  char latest_version[32];
  bool checked;
  bool update_available;
  bool install_supported;
  bool skipped;
};

/** Mount the LittleFS partition holding the web assets. */
bool begin();

/** Start/stop the STA-mode web server. */
void startStaServer();
void stopStaServer();
void handleClient();
bool serverActive();

/** Fetch the latest stable release and refresh the cached update status. */
bool refreshOtaUpdateStatus(OtaUpdateStatus* out, char* error,
                            size_t error_capacity);

/** Return the most recently checked release status. */
OtaUpdateStatus otaUpdateStatus();

/** Dismiss the currently available release until a newer version is published. */
bool skipOtaUpdate(const char* version, char* error, size_t error_capacity);

/** Install the latest release's app and LittleFS images as a matched pair. */
bool installLatestRelease(bool verify_sha256, size_t* app_bytes,
                          size_t* filesystem_bytes, char* error,
                          size_t error_capacity);

}  // namespace services::web
