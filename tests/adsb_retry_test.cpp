#include "services/adsb_retry.h"
#include "services/adsb_client.h"

#include <cassert>
#include <cstdint>
#include <limits>

int main() {
  using services::adsb::retry::deadlineMs;
  using services::adsb::retry::failureDeadlineMs;
  using services::adsb::retry::parse;
  uint64_t delay = 0;

  assert(parse(" 120\t", false, 0, &delay) && delay == 120);
  assert(parse("0", false, 0, &delay) && delay == 0);
  assert(!parse("", true, 0, &delay));
  assert(!parse("-1", true, 0, &delay));
  assert(!parse("12x", true, 0, &delay));
  assert(parse("999999999999999999999999999999", false, 0, &delay));
  assert(delay == std::numeric_limits<uint64_t>::max());
  assert(deadlineMs(4294967000ULL, 120) == 4295087000ULL);
  assert(deadlineMs(42, delay) == std::numeric_limits<uint64_t>::max());
  assert(failureDeadlineMs(1000, 2000, 120) == 121000);
  assert(failureDeadlineMs(1000, 2000, 0) == 3000);
  assert(failureDeadlineMs(1000, 30000, 1) == 31000);

  constexpr uint64_t now = 784111700;
  assert(parse("Sun, 06 Nov 1994 08:49:37 GMT", true, now, &delay) && delay == 78);
  assert(parse("Sunday, 06-Nov-94 08:49:37 GMT", true, now, &delay) && delay == 78);
  assert(parse("Sun Nov  6 08:49:37 1994", true, now, &delay) && delay == 78);
  assert(parse("Friday, 31-Dec-76 23:59:59 GMT", true, 1767225600, &delay) && delay == 0);
  assert(parse("Sun, 06 Nov 1994 08:49:37 GMT", true, now + 100, &delay) && delay == 0);
  assert(!parse("Sun, 06 Nov 1994 08:49:37 GMT", false, now, &delay));
  assert(parse("Tue, 29 Feb 2000 00:00:00 GMT", true, 951782399, &delay) && delay == 2);
  assert(!parse("Mon, 29 Feb 1999 00:00:00 GMT", true, now, &delay));
  assert(!parse("Sun, 06 Nov 1994 08:49:37 UTC", true, now, &delay));

  services::adsb::Stats stats;
  stats.aircraft_snapshot_age_sec = 15;
  assert(!services::adsb::isSnapshotStale(stats));
  stats.has_aircraft_snapshot = true;
  stats.aircraft_snapshot_age_sec = 14;
  assert(!services::adsb::isSnapshotStale(stats));
  stats.aircraft_snapshot_age_sec = 15;
  assert(services::adsb::isSnapshotStale(stats));
}
