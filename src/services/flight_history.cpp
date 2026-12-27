#include "services/flight_history.h"
#include "services/flight_history_format.h"

#include <Arduino.h>
#include <LittleFS.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <limits>
#include <vector>

#include "config.h"
#include "services/radar_location.h"
#include "services/time_sync.h"
#include "services/persistent_storage.h"

namespace services::flight_history {

#define LittleFS services::persistentStorage()

#if PLANE_RADAR_ENABLE_FLIGHT_HISTORY
namespace {

constexpr char kRootDir[] = "/history";
constexpr unsigned long kInactivityMs = 1UL * 60UL * 1000UL;
constexpr uint32_t kMinRecordDurationSec = 60;
constexpr uint32_t kRetentionDays = 30;
constexpr uint32_t kCapacityCheckIntervalMs = 60UL * 60UL * 1000UL;
constexpr size_t kMaxActiveSessions = services::adsb::kMaxAircraft;
constexpr uint16_t kInvalidDeg10 = 65535;
constexpr float kEarthRadiusKm = 6371.0f;
constexpr float kPi = 3.14159265358979323846f;

struct ActiveSession {
  bool valid = false;
  bool seen = false;
  bool has_prev_track = false;
  uint16_t prev_track_deg10 = 0;
  uint32_t last_seen_ms = 0;
  FlightHistoryRecord record = {};
};

using FlightHistoryRecordV1 = format::RecordV1;
using FlightHistoryRecordV2 = format::RecordV2;
using FlightHistoryRecordV3 = format::RecordV3;

ActiveSession s_active[kMaxActiveSessions] = {};
uint32_t s_last_prune_day = 0;
uint32_t s_last_capacity_check_ms = 0;

// Completed records are buffered in RAM and flushed in batches: each flash
// write stalls the shared SPI bus and makes the RGB LCD jitter.
constexpr size_t kMaxPendingRecords = 24;
constexpr uint32_t kFlushIntervalMs = 60UL * 1000UL;
FlightHistoryRecord s_pending[kMaxPendingRecords] = {};
size_t s_pending_count = 0;
uint32_t s_last_flush_ms = 0;

uint32_t currentUnix() {
  return static_cast<uint32_t>(timeSync_getUnixTime());
}

uint32_t yyyymmddFromUnix(uint32_t unix_time) {
  time_t t = static_cast<time_t>(unix_time);
  struct tm tm_utc {};
  gmtime_r(&t, &tm_utc);
  return static_cast<uint32_t>((tm_utc.tm_year + 1900) * 10000 +
                               (tm_utc.tm_mon + 1) * 100 + tm_utc.tm_mday);
}

void ensureRootDir() {
  services::PersistentStorageLock lock;
  LittleFS.mkdir(kRootDir);
}

float toRadians(float deg) {
  return deg * kPi / 180.0f;
}

uint16_t normalizeDeg10(int value) {
  while (value < 0) {
    value += 3600;
  }
  while (value >= 3600) {
    value -= 3600;
  }
  return static_cast<uint16_t>(value);
}

uint16_t shortestDeltaDeg10(uint16_t a, uint16_t b) {
  int delta = static_cast<int>(a) - static_cast<int>(b);
  while (delta > 1800) {
    delta -= 3600;
  }
  while (delta < -1800) {
    delta += 3600;
  }
  return static_cast<uint16_t>(abs(delta));
}

float greatCircleDistanceKm(float lat1, float lon1, float lat2, float lon2) {
  const float lat1_rad = toRadians(lat1);
  const float lat2_rad = toRadians(lat2);
  const float d_lat = toRadians(lat2 - lat1);
  const float d_lon = toRadians(lon2 - lon1);
  const float sin_dlat = sinf(d_lat * 0.5f);
  const float sin_dlon = sinf(d_lon * 0.5f);
  const float a = sin_dlat * sin_dlat +
                  cosf(lat1_rad) * cosf(lat2_rad) * sin_dlon * sin_dlon;
  const float c = 2.0f * atan2f(sqrtf(a), sqrtf(1.0f - a));
  return kEarthRadiusKm * c;
}

uint16_t bearingDeg10(float lat1, float lon1, float lat2, float lon2) {
  const float lat1_rad = toRadians(lat1);
  const float lat2_rad = toRadians(lat2);
  const float d_lon = toRadians(lon2 - lon1);
  const float y = sinf(d_lon) * cosf(lat2_rad);
  const float x = cosf(lat1_rad) * sinf(lat2_rad) -
                  sinf(lat1_rad) * cosf(lat2_rad) * cosf(d_lon);
  const float brng_deg = atan2f(y, x) * 180.0f / kPi;
  return normalizeDeg10(static_cast<int>(lroundf(brng_deg * 10.0f)));
}

bool isValidIdentity(const services::adsb::Aircraft& ac) {
  return ac.hex[0] != '\0';
}

bool identityMatches(const ActiveSession& session, const services::adsb::Aircraft& ac) {
  if (!session.valid || !isValidIdentity(ac)) {
    return false;
  }
  if (strcmp(session.record.hex, ac.hex) != 0) {
    return false;
  }
  if (session.record.callsign[0] == '\0' || ac.callsign[0] == '\0') {
    return true;
  }
  return strcmp(session.record.callsign, ac.callsign) == 0;
}

void updateIdentity(FlightHistoryRecord& record, const services::adsb::Aircraft& ac) {
  strlcpy(record.hex, ac.hex, sizeof(record.hex));
  if (ac.callsign[0] != '\0') {
    strlcpy(record.callsign, ac.callsign, sizeof(record.callsign));
  }
  if (ac.squawk[0] != '\0') {
    strlcpy(record.squawk, ac.squawk, sizeof(record.squawk));
  }
  if (ac.dep_icao[0] != '\0') {
    strlcpy(record.dep_icao, ac.dep_icao, sizeof(record.dep_icao));
  }
  if (ac.dest_icao[0] != '\0') {
    strlcpy(record.dest_icao, ac.dest_icao, sizeof(record.dest_icao));
  }
}

void updateMetrics(ActiveSession& session, const services::adsb::Aircraft& ac) {
  FlightHistoryRecord& record = session.record;
  int speed_x10_raw = static_cast<int>(lroundf(ac.gs_knots * 10.0f));
  if (speed_x10_raw < 0) {
    speed_x10_raw = 0;
  } else if (speed_x10_raw > 65535) {
    speed_x10_raw = 65535;
  }
  const uint16_t speed_x10 = static_cast<uint16_t>(speed_x10_raw);
  if (speed_x10 > record.max_speed_x10) {
    record.max_speed_x10 = speed_x10;
  }
  if (ac.alt_ft > record.max_alt_ft) {
    record.max_alt_ft = ac.alt_ft;
  }
  if (ac.vert_rate_fpm != services::adsb::kInvalidVerticalRateFpm) {
    const int abs_vr = abs(ac.vert_rate_fpm);
    if (abs_vr > record.max_abs_vert_rate_fpm) {
      record.max_abs_vert_rate_fpm = static_cast<int16_t>(
          std::min<int>(abs_vr, std::numeric_limits<int16_t>::max()));
    }
  }

  const float center_lat = static_cast<float>(services::location::lat());
  const float center_lon = static_cast<float>(services::location::lon());
  const uint16_t bearing = bearingDeg10(center_lat, center_lon, ac.lat, ac.lon);
  if (record.first_bearing_deg10 == kInvalidDeg10) {
    record.first_bearing_deg10 = bearing;
  }
  record.last_bearing_deg10 = bearing;

  const float range_km = greatCircleDistanceKm(center_lat, center_lon, ac.lat, ac.lon);
  uint32_t range_dm = static_cast<uint32_t>(lroundf(range_km * 10.0f));
  if (range_dm > 65535UL) {
    range_dm = 65535UL;
  }
  if (static_cast<uint16_t>(range_dm) < record.min_range_dm) {
    record.min_range_dm = static_cast<uint16_t>(range_dm);
  }

  if (ac.track_valid) {
    const uint16_t track_deg10 = normalizeDeg10(static_cast<int>(lroundf(ac.track_deg * 10.0f)));
    if (record.first_track_deg10 < 0) {
      record.first_track_deg10 = static_cast<int16_t>(track_deg10);
    }
    record.last_track_deg10 = static_cast<int16_t>(track_deg10);
    if (session.has_prev_track) {
      const uint16_t delta = shortestDeltaDeg10(track_deg10, session.prev_track_deg10);
      uint32_t turn = static_cast<uint32_t>(record.total_turn_deg10) + delta;
      if (turn > 65535UL) {
        turn = 65535UL;
      }
      record.total_turn_deg10 = static_cast<uint16_t>(turn);
    }
    session.prev_track_deg10 = track_deg10;
    session.has_prev_track = true;
    if (record.track_samples < 65535) {
      ++record.track_samples;
    }
  }

  updateIdentity(record, ac);
  ++record.sightings;
}

void touchSession(ActiveSession& session, const services::adsb::Aircraft& ac,
                  uint32_t now_unix, uint32_t now_ms) {
  if (!session.valid) {
    session.valid = true;
    session.record.first_seen_unix = now_unix;
    session.record.last_seen_unix = now_unix;
    session.record.sightings = 0;
    session.record.max_speed_x10 = 0;
    session.record.min_range_dm = 65535;
    session.record.first_bearing_deg10 = kInvalidDeg10;
    session.record.last_bearing_deg10 = kInvalidDeg10;
    session.record.total_turn_deg10 = 0;
    session.record.first_track_deg10 = -1;
    session.record.last_track_deg10 = -1;
    session.record.max_abs_vert_rate_fpm = 0;
    session.record.track_samples = 0;
    session.record.max_alt_ft = -1;
    session.record.hex[0] = '\0';
    session.record.callsign[0] = '\0';
    session.record.squawk[0] = '\0';
    session.record.dep_icao[0] = '\0';
    session.record.dest_icao[0] = '\0';
    session.has_prev_track = false;
    session.prev_track_deg10 = 0;
  }
  session.seen = true;
  session.last_seen_ms = now_ms;
  session.record.last_seen_unix = now_unix;
  updateMetrics(session, ac);
}

// Writes all buffered records, keeping one file handle open per day file.
void flushPendingRecords() {
  if (s_pending_count == 0) {
    s_last_flush_ms = millis();
    return;
  }

  services::PersistentStorageLock lock;
  ensureRootDir();
  bool written_flag[kMaxPendingRecords] = {};
  for (size_t i = 0; i < s_pending_count; ++i) {
    if (written_flag[i]) continue;

    time_t t = static_cast<time_t>(s_pending[i].first_seen_unix);
    struct tm tm_utc {};
    gmtime_r(&t, &tm_utc);
    char path[40];
    snprintf(path, sizeof(path), "%s/%04d%02d%02d.v4.bin", kRootDir,
             tm_utc.tm_year + 1900, tm_utc.tm_mon + 1, tm_utc.tm_mday);

    File f = LittleFS.open(path, "a");
    if (!f) {
      PR_SERIAL.printf("[History] Failed to open %s\n", path);
      written_flag[i] = true;
      continue;
    }

    for (size_t j = i; j < s_pending_count; ++j) {
      if (written_flag[j]) continue;
      time_t tj = static_cast<time_t>(s_pending[j].first_seen_unix);
      struct tm tm_j {};
      gmtime_r(&tj, &tm_j);
      char path_j[40];
      snprintf(path_j, sizeof(path_j), "%s/%04d%02d%02d.v4.bin", kRootDir,
               tm_j.tm_year + 1900, tm_j.tm_mon + 1, tm_j.tm_mday);
      if (strcmp(path_j, path) != 0) continue;

      const size_t written =
          f.write(reinterpret_cast<const uint8_t*>(&s_pending[j]), sizeof(s_pending[j]));
      if (written != sizeof(s_pending[j])) {
        PR_SERIAL.printf("[History] Short write for %s\n", path);
      }
      written_flag[j] = true;
    }
    f.close();
  }

  s_pending_count = 0;
  s_last_flush_ms = millis();
}

void writeRecord(const FlightHistoryRecord& record) {
  if (record.hex[0] == '\0' || record.first_seen_unix == 0 || record.last_seen_unix == 0) {
    return;
  }
  if (record.callsign[0] == '\0') {
    return;
  }
  if (record.last_seen_unix <= record.first_seen_unix) {
    return;
  }
  const uint32_t duration_sec = record.last_seen_unix - record.first_seen_unix;
  if (duration_sec < kMinRecordDurationSec) {
    return;
  }

  if (s_pending_count >= kMaxPendingRecords) {
    flushPendingRecords();
  }
  if (s_pending_count < kMaxPendingRecords) {
    s_pending[s_pending_count++] = record;
  }
}

void resetSessions() {
  for (auto& session : s_active) {
    session = ActiveSession{};
  }
}

void closeSession(ActiveSession& session) {
  writeRecord(session.record);
  session = ActiveSession{};
}

bool preserveRoutesFromFile(const char* path) {
  File file = LittleFS.open(path, "r");
  if (!file) {
    return false;
  }

  const size_t file_size = static_cast<size_t>(file.size());
  bool ok = true;
  const format::Version version = format::classify(path, file_size);
  if (version == format::Version::kInvalid && file_size != 0) {
    PR_SERIAL.printf("[History] Unrecognized record format: %s\n", path);
    file.close();
    return false;
  }
  if (version == format::Version::kV4) {
    FlightHistoryRecord record = {};
    while (file.read(reinterpret_cast<uint8_t*>(&record), sizeof(record)) == sizeof(record)) {
      format::discardRetiredProviderRoute(record);
      ok = services::adsb::preserveFlightHistoryRoute(
               record.callsign, record.dep_icao, record.dest_icao, record.last_seen_unix) && ok;
    }
  } else if (version == format::Version::kV3) {
    FlightHistoryRecordV3 record = {};
    while (file.read(reinterpret_cast<uint8_t*>(&record), sizeof(record)) == sizeof(record)) {
      ok = services::adsb::preserveFlightHistoryRoute(
               record.base.callsign, record.base.dep_icao, record.base.dest_icao,
               record.base.last_seen_unix) && ok;
    }
  } else if (version == format::Version::kV2) {
    FlightHistoryRecordV2 record = {};
    while (file.read(reinterpret_cast<uint8_t*>(&record), sizeof(record)) == sizeof(record)) {
      ok = services::adsb::preserveFlightHistoryRoute(
               record.callsign, record.dep_icao, record.dest_icao, record.last_seen_unix) && ok;
    }
  }
  file.close();
  return ok;
}

void pruneOldFiles(uint32_t now_unix) {
  const uint32_t day = now_unix / 86400UL;
  const uint32_t now_ms = millis();
  const bool prune_by_age = day != 0 && s_last_prune_day != day;
  const bool check_capacity = s_last_capacity_check_ms == 0 ||
      static_cast<uint32_t>(now_ms - s_last_capacity_check_ms) >= kCapacityCheckIntervalMs;
  if (!prune_by_age && !check_capacity) {
    return;
  }
  if (prune_by_age) {
    s_last_prune_day = day;
  }
  if (check_capacity) {
    s_last_capacity_check_ms = now_ms;
  }

  const uint32_t cutoff_date = yyyymmddFromUnix(
      (now_unix > (kRetentionDays * 86400UL)) ? (now_unix - (kRetentionDays * 86400UL)) : 0);

  struct HistoryFile {
    uint32_t date;
    size_t size;
    char path[48];
  };
  std::vector<HistoryFile> files;

  services::PersistentStorageLock lock;
  File root = LittleFS.open(kRootDir);
  if (!root || !root.isDirectory()) {
    return;
  }

  for (File file = root.openNextFile(); file; file = root.openNextFile()) {
    const char* name = file.name();
    if (name == nullptr) {
      file.close();
      continue;
    }
    const char* basename = strrchr(name, '/');
    basename = basename == nullptr ? name : basename + 1;
    const size_t basename_len = strlen(basename);
    if (!((basename_len == 12 && strcmp(basename + 8, ".bin") == 0) ||
          (basename_len == 15 && strcmp(basename + 8, ".v4.bin") == 0))) {
      file.close();
      continue;
    }
    char date_buf[9];
    memcpy(date_buf, basename, 8);
    date_buf[8] = '\0';
    const uint32_t file_day = static_cast<uint32_t>(strtoul(date_buf, nullptr, 10));
    HistoryFile history_file = {};
    history_file.date = file_day;
    history_file.size = static_cast<size_t>(file.size());
    snprintf(history_file.path, sizeof(history_file.path), "%s/%s", kRootDir, basename);
    file.close();
    if (file_day == 0) {
      continue;
    }
    files.push_back(history_file);
  }
  root.close();

  std::sort(files.begin(), files.end(), [](const HistoryFile& lhs, const HistoryFile& rhs) {
    return lhs.date < rhs.date;
  });

  size_t history_bytes = 0;
  for (const auto& history_file : files) {
    if (cutoff_date != 0 && history_file.date < cutoff_date &&
        preserveRoutesFromFile(history_file.path) && LittleFS.remove(history_file.path)) {
      continue;
    }
    history_bytes += history_file.size;
  }

  const size_t total_bytes = static_cast<size_t>(LittleFS.totalBytes());
  const size_t history_budget = total_bytes * 3 / 4;
  if (history_budget == 0) {
    return;
  }
  for (const auto& history_file : files) {
    if (history_bytes <= history_budget) {
      break;
    }
    if (cutoff_date != 0 && history_file.date < cutoff_date) {
      continue;
    }
    if (preserveRoutesFromFile(history_file.path) && LittleFS.remove(history_file.path)) {
      history_bytes -= std::min(history_bytes, history_file.size);
    }
  }
}

ActiveSession* findSession(const services::adsb::Aircraft& ac) {
  for (auto& session : s_active) {
    if (identityMatches(session, ac)) {
      return &session;
    }
  }
  return nullptr;
}

ActiveSession* allocateSession(uint32_t now_ms) {
  for (auto& session : s_active) {
    if (!session.valid) {
      session.last_seen_ms = now_ms;
      return &session;
    }
  }

  ActiveSession* oldest = nullptr;
  for (auto& session : s_active) {
    if (oldest == nullptr || session.last_seen_ms < oldest->last_seen_ms) {
      oldest = &session;
    }
  }
  if (oldest != nullptr) {
    closeSession(*oldest);
    oldest->last_seen_ms = now_ms;
  }
  return oldest;
}

void expireSessions(uint32_t now_ms) {
  for (auto& session : s_active) {
    if (!session.valid || session.seen) {
      continue;
    }
    if (static_cast<uint32_t>(now_ms - session.last_seen_ms) >= kInactivityMs) {
      closeSession(session);
    }
  }
}

bool readOneRecord(File& file, FlightHistoryRecord& out) {
  const size_t n = file.read(reinterpret_cast<uint8_t*>(&out), sizeof(out));
  if (n != sizeof(out)) return false;
  format::discardRetiredProviderRoute(out);
  return true;
}

void convertRecordV1ToCurrent(const FlightHistoryRecordV1& in, FlightHistoryRecord* out) {
  if (out == nullptr) {
    return;
  }
  *out = FlightHistoryRecord{};
  out->first_seen_unix = in.first_seen_unix;
  out->last_seen_unix = in.last_seen_unix;
  out->sightings = in.sightings;
  out->track_samples = in.track_samples;
  out->max_speed_x10 = in.max_speed_x10;
  out->min_range_dm = in.min_range_dm;
  out->first_bearing_deg10 = in.first_bearing_deg10;
  out->last_bearing_deg10 = in.last_bearing_deg10;
  out->total_turn_deg10 = in.total_turn_deg10;
  out->first_track_deg10 = in.first_track_deg10;
  out->last_track_deg10 = in.last_track_deg10;
  out->max_abs_vert_rate_fpm = in.max_abs_vert_rate_fpm;
  out->max_alt_ft = in.max_alt_ft;
  strlcpy(out->hex, in.hex, sizeof(out->hex));
  strlcpy(out->callsign, in.callsign, sizeof(out->callsign));
  strlcpy(out->squawk, in.squawk, sizeof(out->squawk));
}

void convertRecordV2ToCurrent(const FlightHistoryRecordV2& in, FlightHistoryRecord* out) {
  if (out == nullptr) {
    return;
  }
  *out = FlightHistoryRecord{};
  out->first_seen_unix = in.first_seen_unix;
  out->last_seen_unix = in.last_seen_unix;
  out->sightings = in.sightings;
  out->track_samples = in.track_samples;
  out->max_speed_x10 = in.max_speed_x10;
  out->min_range_dm = in.min_range_dm;
  out->first_bearing_deg10 = in.first_bearing_deg10;
  out->last_bearing_deg10 = in.last_bearing_deg10;
  out->total_turn_deg10 = in.total_turn_deg10;
  out->first_track_deg10 = in.first_track_deg10;
  out->last_track_deg10 = in.last_track_deg10;
  out->max_abs_vert_rate_fpm = in.max_abs_vert_rate_fpm;
  out->max_alt_ft = in.max_alt_ft;
  strlcpy(out->hex, in.hex, sizeof(out->hex));
  strlcpy(out->callsign, in.callsign, sizeof(out->callsign));
  strlcpy(out->squawk, in.squawk, sizeof(out->squawk));
  strlcpy(out->dep_icao, in.dep_icao, sizeof(out->dep_icao));
  strlcpy(out->dest_icao, in.dest_icao, sizeof(out->dest_icao));
}

void loadRecordsFromDir(const char* root_dir,
                        std::vector<FlightHistoryRecord>& out,
                        HistoryStorageStats* stats) {
  services::PersistentStorageLock lock;
  File root = LittleFS.open(root_dir);
  if (!root || !root.isDirectory()) {
    return;
  }

  for (File file = root.openNextFile(); file; file = root.openNextFile()) {
    const char* name = file.name();
    if (name == nullptr) {
      file.close();
      continue;
    }
    if (stats != nullptr) {
      ++stats->file_count;
      stats->used_bytes += static_cast<uint32_t>(file.size());
    }
    const size_t file_size = static_cast<size_t>(file.size());
    if (file_size == 0) {
      file.close();
      continue;
    }

    const format::Version version = format::classify(name, file_size);
    if (version == format::Version::kV4) {
      FlightHistoryRecord record = {};
      bool ok = readOneRecord(file, record);
      while (ok) {
        out.push_back(record);
        if (stats != nullptr) {
          ++stats->record_count;
        }
        ok = readOneRecord(file, record);
      }
    } else if (version == format::Version::kV3) {
      FlightHistoryRecordV3 v3_record = {};
      while (file.read(reinterpret_cast<uint8_t*>(&v3_record), sizeof(v3_record)) ==
             sizeof(v3_record)) {
        FlightHistoryRecord converted = {};
        memcpy(&converted, &v3_record, sizeof(v3_record));
        out.push_back(converted);
        if (stats != nullptr) {
          ++stats->record_count;
        }
      }
    } else if (version == format::Version::kV2) {
      FlightHistoryRecordV2 v2_record = {};
      const size_t v2_size = sizeof(FlightHistoryRecordV2);
      while (file.read(reinterpret_cast<uint8_t*>(&v2_record), v2_size) == v2_size) {
        FlightHistoryRecord converted = {};
        convertRecordV2ToCurrent(v2_record, &converted);
        out.push_back(converted);
        if (stats != nullptr) {
          ++stats->record_count;
        }
      }
    } else if (version == format::Version::kV1) {
      FlightHistoryRecordV1 old_record = {};
      const size_t old_size = sizeof(FlightHistoryRecordV1);
      while (file.read(reinterpret_cast<uint8_t*>(&old_record), old_size) == old_size) {
        FlightHistoryRecord converted = {};
        convertRecordV1ToCurrent(old_record, &converted);
        out.push_back(converted);
        if (stats != nullptr) {
          ++stats->record_count;
        }
      }
    } else {
      PR_SERIAL.printf("[History] Unrecognized record format: %s\n", name);
    }
    file.close();
  }
}

void clearDir(const char* root_dir, bool* ok) {
  services::PersistentStorageLock lock;
  File root = LittleFS.open(root_dir);
  if (!root || !root.isDirectory()) {
    return;
  }

  std::vector<String> files;
  for (File file = root.openNextFile(); file; file = root.openNextFile()) {
    const char* name = file.name();
    if (name != nullptr) {
      const char* basename = strrchr(name, '/');
      files.emplace_back(basename == nullptr ? name : basename + 1);
    }
    file.close();
  }

  for (const auto& name : files) {
    String path = String(root_dir) + "/" + name;
    *ok = LittleFS.remove(path) && *ok;
  }
}

}  // namespace

void init() {
  ensureRootDir();
  resetSessions();
  pruneOldFiles(currentUnix());
}

void observeSnapshot(const services::adsb::Aircraft* aircraft, size_t count) {
  if (aircraft == nullptr) {
    return;
  }

  const uint32_t now_ms = millis();
  const uint32_t now_unix = currentUnix();
  pruneOldFiles(now_unix);

  for (auto& session : s_active) {
    session.seen = false;
  }

  for (size_t i = 0; i < count; ++i) {
    const auto& ac = aircraft[i];
    if (!isValidIdentity(ac)) {
      continue;
    }

    ActiveSession* session = findSession(ac);
    if (session == nullptr) {
      session = allocateSession(now_ms);
      if (session == nullptr) {
        continue;
      }
      session->valid = true;
      session->record = FlightHistoryRecord{};
      session->record.first_seen_unix = now_unix;
      session->record.last_seen_unix = now_unix;
      session->record.max_alt_ft = -1;
      strlcpy(session->record.location_name, services::location::activeLocationName(),
              sizeof(session->record.location_name));
      updateIdentity(session->record, ac);
    }

    touchSession(*session, ac, now_unix, now_ms);
  }

  expireSessions(now_ms);

  if (s_pending_count > 0 &&
      (s_last_flush_ms == 0 || now_ms - s_last_flush_ms >= kFlushIntervalMs)) {
    flushPendingRecords();
  }
}

void loadRecords(std::vector<FlightHistoryRecord>& out, HistoryStorageStats* stats) {
  out.clear();
  if (stats != nullptr) {
    *stats = HistoryStorageStats{};
  }

  services::PersistentStorageLock lock;
  ensureRootDir();
  loadRecordsFromDir(kRootDir, out, stats);

  if (stats != nullptr) {
    stats->total_bytes = static_cast<uint32_t>(LittleFS.totalBytes());
  }
}

bool lookupRecentRouteByCallsign(const char* callsign, char* dep_out, size_t dep_len,
                                 char* dest_out, size_t dest_len,
                                 uint32_t* last_seen_unix) {
  if (dep_out == nullptr || dest_out == nullptr || dep_len == 0 || dest_len == 0) {
    return false;
  }
  dep_out[0] = '\0';
  dest_out[0] = '\0';
  if (last_seen_unix != nullptr) {
    *last_seen_unix = 0;
  }
  if (callsign == nullptr || callsign[0] == '\0') {
    return false;
  }

  std::vector<FlightHistoryRecord> records;
  loadRecords(records, nullptr);

  uint32_t newest_seen = 0;
  const FlightHistoryRecord* best = nullptr;
  for (const auto& record : records) {
    if (record.callsign[0] == '\0' || strcmp(record.callsign, callsign) != 0) {
      continue;
    }
    if (record.dep_icao[0] == '\0' || record.dest_icao[0] == '\0') {
      continue;
    }
    if (best == nullptr || record.last_seen_unix > newest_seen) {
      best = &record;
      newest_seen = record.last_seen_unix;
    }
  }

  if (best == nullptr) {
    return false;
  }

  strlcpy(dep_out, best->dep_icao, dep_len);
  strlcpy(dest_out, best->dest_icao, dest_len);
  if (last_seen_unix != nullptr) {
    *last_seen_unix = newest_seen;
  }
  return true;
}

bool clearAll() {
  resetSessions();
  s_pending_count = 0;
  bool ok = true;
  clearDir(kRootDir, &ok);
  s_last_prune_day = 0;
  s_last_capacity_check_ms = 0;
  return ok;
}

#else

void init() {}

void observeSnapshot(const services::adsb::Aircraft*, size_t) {}

void loadRecords(std::vector<FlightHistoryRecord>& out, HistoryStorageStats* stats) {
  out.clear();
  if (stats != nullptr) {
    *stats = HistoryStorageStats{};
  }
}

bool lookupRecentRouteByCallsign(const char*, char* dep_out, size_t,
                                 char* dest_out, size_t,
                                 uint32_t* last_seen_unix) {
  if (dep_out != nullptr) {
    dep_out[0] = '\0';
  }
  if (dest_out != nullptr) {
    dest_out[0] = '\0';
  }
  if (last_seen_unix != nullptr) {
    *last_seen_unix = 0;
  }
  return false;
}

bool clearAll() { return true; }

#endif

}  // namespace services::flight_history