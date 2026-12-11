#pragma once

#include <cstdint>

namespace services::weather {

enum class TemperatureUnit : uint8_t {
	kFahrenheit,
	kCelsius,
};

constexpr int kForecastDays = 3;

struct DayForecast {
	bool valid = false;
	int64_t date_epoch = 0;      // UTC epoch seconds (start of local day from source)
	int weather_code = 1001;     // mapped weather code used by on-screen icon logic
	float temp_min = 0.0f;
	float temp_max = 0.0f;
	int precip_probability = -1; // percent, -1 when unavailable
};

struct ForecastData {
	bool valid = false;
	TemperatureUnit unit = TemperatureUnit::kFahrenheit;
	float current_temp = 0.0f;
	int current_humidity = 0;
	int current_weather_code = 1001;
	int64_t sunrise_epoch = 0;   // UTC epoch seconds
	int64_t sunset_epoch = 0;    // UTC epoch seconds
	DayForecast days[kForecastDays];
	unsigned long fetched_ms = 0;
};

void init();
void poll();
void pollNow();
void invalidate();

bool hasTemperature();
const char* temperatureLabel();
uint32_t weatherAgeSeconds();
void setBriefingMetar(const char* decoded);
const char* briefingMetarDecoded();

// Briefing METAR cache shared by the portal and the on-screen briefing view.
bool fetchBriefingMetarNow(const char* icao);   // blocking; call off the UI loop
void requestBriefingMetar(const char* icao);    // async refresh on a worker task
bool briefingMetarPending();
const char* briefingMetarRaw();
const char* briefingMetarAirport();
uint32_t briefingMetarObsUnix();
unsigned long briefingMetarFetchMs();
TemperatureUnit temperatureUnit();
const char* temperatureUnitCode();
void saveTemperatureUnitFromPortal(const char* unit_value);

bool hasForecast();
const ForecastData& forecast();
bool fetchForecastForLocation(double latitude, double longitude,
                              ForecastData* out_forecast,
                              bool (*cancelled)() = nullptr);

}  // namespace services::weather