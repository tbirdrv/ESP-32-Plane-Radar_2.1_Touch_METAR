#include "services/adsb_polling.h"

#include <cassert>
#include <limits>

int main() {
  using namespace services::adsb;
  assert(!pollingAllowed(true, false));
  assert(!pollingAllowed(true, true));
  assert(!pollingAllowed(false, true));
  assert(pollingAllowed(false, false));
  TrafficSpeedSummary summary;
  assert(speedAdaptiveFetchIntervalMs(summary) == 10000);

  addTrafficSpeed(summary, 0.0f, true);
  assert(speedAdaptiveFetchIntervalMs(summary) == 8000);
  addTrafficSpeed(summary, 100.0f, true);
  assert(speedAdaptiveFetchIntervalMs(summary) == 8000);
  addTrafficSpeed(summary, 200.0f, true);
  assert(speedAdaptiveFetchIntervalMs(summary) == 4500);
  addTrafficSpeed(summary, 300.0f, true);
  assert(speedAdaptiveFetchIntervalMs(summary) == 3000);
  addTrafficSpeed(summary, 400.0f, true);
  assert(speedAdaptiveFetchIntervalMs(summary) == 2250);
  addTrafficSpeed(summary, 500.0f, true);
  assert(speedAdaptiveFetchIntervalMs(summary) == 2000);

  TrafficSpeedSummary missing;
  addTrafficSpeed(missing, 0.0f, false);
  assert(speedAdaptiveFetchIntervalMs(missing) == 5000);
  addTrafficSpeed(missing, 300.0f, true);
  assert(speedAdaptiveFetchIntervalMs(missing) == 3000);

  TrafficSpeedSummary invalid;
  addTrafficSpeed(invalid, -1.0f, true);
  assert(speedAdaptiveFetchIntervalMs(invalid) == 5000);
  TrafficSpeedSummary nonfinite;
  addTrafficSpeed(nonfinite, std::numeric_limits<float>::quiet_NaN(), true);
  assert(speedAdaptiveFetchIntervalMs(nonfinite) == 5000);
}
