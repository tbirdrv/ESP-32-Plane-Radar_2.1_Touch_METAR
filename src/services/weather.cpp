#include "services/weather.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>

#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <cstring>

#include "config.h"
#include "data/large_airports.h"
#include "services/persistent_storage.h"
#include "services/radar_location.h"

namespace services::weather {

namespace {

constexpr char kPrefsNamespace[] = "weather";
constexpr char kPrefsUnitKey[] = "tempUnit";
constexpr unsigned long kFetchIntervalMs = 10UL * 60UL * 1000UL;
constexpr unsigned long kRetryIntervalMs = 15UL * 1000UL;
constexpr uint16_t kConnectTimeoutMs = 3000;
constexpr uint16_t kRequestTimeoutMs = 7000;
constexpr uint16_t kTlsHandshakeTimeoutSec = 5;
constexpr double kLocationChangeThreshold = 0.0001;

char s_temperature_label[16] = "";
char s_briefing_metar_decoded[256] = "";
char s_briefing_metar_raw[192] = "";
char s_briefing_metar_airport[5] = "";
char s_briefing_metar_request[5] = "";
uint32_t s_briefing_metar_obs_unix = 0;
unsigned long s_briefing_metar_fetch_ms = 0;
volatile bool s_briefing_metar_pending = false;
SemaphoreHandle_t s_briefing_metar_mutex = nullptr;
TaskHandle_t s_briefing_metar_task = nullptr;
bool s_has_temperature = false;
TemperatureUnit s_temperature_unit = TemperatureUnit::kFahrenheit;
ForecastData s_forecast_data{};
bool s_has_forecast = false;
double s_last_lat = NAN;
double s_last_lon = NAN;
unsigned long s_last_attempt_ms = 0;
unsigned long s_last_success_ms = 0;

const char* unitCode(TemperatureUnit unit) {
  return unit == TemperatureUnit::kCelsius ? "C" : "F";
}

void writePlaceholderLabel() {
  snprintf(s_temperature_label, sizeof(s_temperature_label), "--%s",
           unitCode(s_temperature_unit));
}

bool locationChanged(double lat, double lon) {
  return std::isnan(s_last_lat) || std::isnan(s_last_lon) ||
         fabs(lat - s_last_lat) > kLocationChangeThreshold ||
         fabs(lon - s_last_lon) > kLocationChangeThreshold;
}

void clearCachedTemperature() {
  writePlaceholderLabel();
  s_has_temperature = false;
}

void clearCachedForecast() {
  s_forecast_data = ForecastData{};
  s_forecast_data.unit = s_temperature_unit;
  s_has_forecast = false;
}

int wmoToWeatherCode(int wmo) {
  // Map Open-Meteo WMO codes to stable icon-oriented weather codes.
  switch (wmo) {
    case 0: return 1000;            // clear
    case 1: return 1100;            // mostly clear
    case 2: return 1101;            // partly cloudy
    case 3: return 1001;            // overcast
    case 45:
    case 48: return 2000;           // fog
    case 51:
    case 53:
    case 55: return 4000;           // drizzle
    case 56:
    case 57: return 6000;           // freezing drizzle
    case 61:
    case 80: return 4200;           // light rain / showers
    case 63:
    case 81: return 4001;           // moderate rain
    case 65:
    case 82: return 4201;           // heavy rain
    case 66:
    case 67: return 6001;           // freezing rain
    case 71:
    case 85: return 5100;           // light snow
    case 73:
    case 77: return 5000;           // snow
    case 75:
    case 86: return 5101;           // heavy snow
    case 95:
    case 96:
    case 99: return 8000;           // thunderstorm
    default: return 1001;           // safe cloudy fallback
  }
}

bool parseIntVariant(JsonVariantConst value, int* out_value) {
  if (out_value == nullptr) {
    return false;
  }
  if (value.is<int>()) {
    *out_value = value.as<int>();
    return true;
  }
  if (value.is<float>()) {
    *out_value = static_cast<int>(lroundf(value.as<float>()));
    return true;
  }
  if (value.is<const char*>()) {
    const char* text = value.as<const char*>();
    if (text == nullptr || text[0] == '\0') {
      return false;
    }
    char* end = nullptr;
    const long parsed = strtol(text, &end, 10);
    if (end == text || (end != nullptr && *end != '\0')) {
      return false;
    }
    *out_value = static_cast<int>(parsed);
    return true;
  }
  return false;
}

void loadTemperatureUnit() {
  Preferences prefs;
  if (!prefs.begin(kPrefsNamespace, true)) {
    s_temperature_unit = TemperatureUnit::kFahrenheit;
    return;
  }
  const String saved = prefs.getString(kPrefsUnitKey, "F");
  prefs.end();
  s_temperature_unit =
      (saved.equalsIgnoreCase("C")) ? TemperatureUnit::kCelsius
                                     : TemperatureUnit::kFahrenheit;
}

void saveTemperatureUnit() {
  Preferences prefs;
  if (!prefs.begin(kPrefsNamespace, false)) {
    return;
  }
  prefs.putString(kPrefsUnitKey, unitCode(s_temperature_unit));
  prefs.end();
}

bool parseTemperatureVariant(JsonVariantConst value, float* out_temperature) {
  if (value.is<float>() || value.is<int>()) {
    *out_temperature = value.as<float>();
    return std::isfinite(*out_temperature);
  }
  if (value.is<const char*>()) {
    const char* text = value.as<const char*>();
    if (text == nullptr || text[0] == '\0') {
      return false;
    }
    char* end = nullptr;
    const float parsed = strtof(text, &end);
    if (end == text || (end != nullptr && *end != '\0')) {
      return false;
    }
    *out_temperature = parsed;
    return std::isfinite(*out_temperature);
  }
  return false;
}

bool fetchTemperatureFromOpenMeteo(double lat, double lon, float* out_temperature,
                                   ForecastData* out_forecast,
                                   bool (*cancelled)() = nullptr) {
  String url =
      "https://api.open-meteo.com/v1/forecast?latitude=" +
      String(lat, 4) + "&longitude=" + String(lon, 4) +
      "&current=temperature_2m,relative_humidity_2m,weather_code"
      "&daily=weather_code,temperature_2m_max,temperature_2m_min,"
      "precipitation_probability_max,sunrise,sunset"
      "&timezone=auto&forecast_days=3&timeformat=unixtime"
      "&temperature_unit=" +
      String(s_temperature_unit == TemperatureUnit::kCelsius ? "celsius"
                                                             : "fahrenheit");

  services::PersistentStorageLock lock;
  if (cancelled != nullptr && cancelled()) {
    return false;
  }
  WiFiClientSecure client;
  client.setInsecure();
  client.setTimeout(kRequestTimeoutMs);
  client.setHandshakeTimeout(kTlsHandshakeTimeoutSec);

  HTTPClient http;
  if (!http.begin(client, url)) {
    return false;
  }

  http.addHeader("Accept", "application/json");
  http.addHeader("Accept-Encoding", "identity");
  http.setUserAgent("ESP32-Plane-Radar/1.0");
  http.setReuse(false);
  http.setConnectTimeout(kConnectTimeoutMs);
  http.setTimeout(kRequestTimeoutMs);

  const int code = http.GET();
  if (code != HTTP_CODE_OK) {
    PR_SERIAL.printf("weather: open-meteo HTTP %d\n", code);
    http.end();
    return false;
  }

  JsonDocument filter;
  filter["current"]["temperature_2m"] = true;
    filter["current"]["relative_humidity_2m"] = true;
    filter["current"]["weather_code"] = true;
    filter["daily"]["time"] = true;
    filter["daily"]["weather_code"] = true;
    filter["daily"]["temperature_2m_max"] = true;
    filter["daily"]["temperature_2m_min"] = true;
    filter["daily"]["precipitation_probability_max"] = true;
    filter["daily"]["sunrise"] = true;
    filter["daily"]["sunset"] = true;

  JsonDocument doc;
    const String payload = http.getString();
    const DeserializationError err = deserializeJson(
      doc, payload, DeserializationOption::Filter(filter));
  http.end();

  if (err) {
    PR_SERIAL.printf("weather: JSON parse error: %s\n", err.c_str());
    return false;
  }

  float parsed_temp = NAN;
  if (!parseTemperatureVariant(doc["current"]["temperature_2m"], &parsed_temp)) {
    return false;
  }

  if (out_temperature != nullptr) {
    *out_temperature = parsed_temp;
  }

  if (out_forecast != nullptr) {
    ForecastData fresh{};
    fresh.valid = true;
    fresh.unit = s_temperature_unit;
    fresh.current_temp = parsed_temp;
    fresh.current_humidity = doc["current"]["relative_humidity_2m"].is<int>()
                                 ? doc["current"]["relative_humidity_2m"].as<int>()
                                 : 0;
    const int wmo = doc["current"]["weather_code"].is<int>()
                        ? doc["current"]["weather_code"].as<int>()
                        : 3;
    fresh.current_weather_code = wmoToWeatherCode(wmo);

    JsonArrayConst time_arr = doc["daily"]["time"].as<JsonArrayConst>();
    JsonArrayConst code_arr = doc["daily"]["weather_code"].as<JsonArrayConst>();
    JsonArrayConst tmax_arr = doc["daily"]["temperature_2m_max"].as<JsonArrayConst>();
    JsonArrayConst tmin_arr = doc["daily"]["temperature_2m_min"].as<JsonArrayConst>();
    JsonArrayConst precip_arr =
        doc["daily"]["precipitation_probability_max"].as<JsonArrayConst>();
    JsonArrayConst sunrise_arr = doc["daily"]["sunrise"].as<JsonArrayConst>();
    JsonArrayConst sunset_arr = doc["daily"]["sunset"].as<JsonArrayConst>();

    if (!sunrise_arr.isNull() && sunrise_arr.size() > 0) {
      fresh.sunrise_epoch = sunrise_arr[0].as<int64_t>();
    }
    if (!sunset_arr.isNull() && sunset_arr.size() > 0) {
      fresh.sunset_epoch = sunset_arr[0].as<int64_t>();
    }

    const size_t day_count = time_arr.isNull() ? 0 : time_arr.size();
    for (int i = 0; i < kForecastDays && static_cast<size_t>(i) < day_count; ++i) {
      DayForecast day{};
      day.valid = true;
      day.date_epoch = time_arr[i].as<int64_t>();

      int day_wmo = 3;
      if (!code_arr.isNull() && static_cast<size_t>(i) < code_arr.size()) {
        day_wmo = code_arr[i].as<int>();
      }
      day.weather_code = wmoToWeatherCode(day_wmo);

      if (!tmax_arr.isNull() && static_cast<size_t>(i) < tmax_arr.size()) {
        day.temp_max = tmax_arr[i].as<float>();
      }
      if (!tmin_arr.isNull() && static_cast<size_t>(i) < tmin_arr.size()) {
        day.temp_min = tmin_arr[i].as<float>();
      }

      int precip = -1;
      if (!precip_arr.isNull() && static_cast<size_t>(i) < precip_arr.size() &&
          parseIntVariant(precip_arr[i], &precip)) {
        day.precip_probability = precip;
      }

      fresh.days[i] = day;
    }
    fresh.fetched_ms = millis();
    *out_forecast = fresh;
  }

  return true;
}

bool fetchTemperatureFromWttr(double lat, double lon, float* out_temperature) {
  String url = "https://wttr.in/" + String(lat, 4) + "," + String(lon, 4) +
               "?format=j1";

  services::PersistentStorageLock lock;
  WiFiClientSecure client;
  client.setInsecure();
  client.setTimeout(kRequestTimeoutMs);
  client.setHandshakeTimeout(kTlsHandshakeTimeoutSec);

  HTTPClient http;
  if (!http.begin(client, url)) {
    return false;
  }

  http.addHeader("Accept", "application/json");
  http.addHeader("Accept-Encoding", "identity");
  http.setUserAgent("ESP32-Plane-Radar/1.0");
  http.setReuse(false);
  http.setConnectTimeout(kConnectTimeoutMs);
  http.setTimeout(kRequestTimeoutMs);

  const int code = http.GET();
  if (code != HTTP_CODE_OK) {
    PR_SERIAL.printf("weather: wttr.in HTTP %d\n", code);
    http.end();
    return false;
  }

  JsonDocument filter;
  if (s_temperature_unit == TemperatureUnit::kCelsius) {
    filter["current_condition"][0]["temp_C"] = true;
  } else {
    filter["current_condition"][0]["temp_F"] = true;
  }

  JsonDocument doc;
  const DeserializationError err =
      deserializeJson(doc, *http.getStreamPtr(), DeserializationOption::Filter(filter));
  http.end();

  if (err) {
    PR_SERIAL.printf("weather: wttr.in JSON parse error: %s\n", err.c_str());
    return false;
  }

  const char* key =
      (s_temperature_unit == TemperatureUnit::kCelsius) ? "temp_C" : "temp_F";
  return parseTemperatureVariant(doc["current_condition"][0][key], out_temperature);
}

double haversineKm(double lat1_deg, double lon1_deg, double lat2_deg, double lon2_deg) {
  constexpr double kPi = 3.14159265358979323846;
  constexpr double kDegToRad = kPi / 180.0;
  constexpr double kEarthRadiusKm = 6371.0;

  const double lat1 = lat1_deg * kDegToRad;
  const double lat2 = lat2_deg * kDegToRad;
  const double dlat = (lat2_deg - lat1_deg) * kDegToRad;
  const double dlon = (lon2_deg - lon1_deg) * kDegToRad;

  const double sin_dlat_2 = std::sin(dlat / 2.0);
  const double sin_dlon_2 = std::sin(dlon / 2.0);
  const double a = sin_dlat_2 * sin_dlat_2 +
                   std::cos(lat1) * std::cos(lat2) * sin_dlon_2 * sin_dlon_2;
  const double c = 2.0 * std::asin(std::sqrt(a));
  return kEarthRadiusKm * c;
}

bool nearestAirportIcao(double lat, double lon, char* out_icao, size_t out_len) {
  if (out_icao == nullptr || out_len < 5) {
    return false;
  }

  size_t best_idx = 0;
  double best_km = 1e12;
  for (size_t i = 0; i < data::large_airports::kAirportCount; ++i) {
    const double ap_lat = static_cast<double>(data::large_airports::kAirports[i].lat_e7) / 1e7;
    const double ap_lon = static_cast<double>(data::large_airports::kAirports[i].lon_e7) / 1e7;
    const double d_km = haversineKm(lat, lon, ap_lat, ap_lon);
    if (d_km < best_km) {
      best_km = d_km;
      best_idx = i;
    }
  }

  strlcpy(out_icao, data::large_airports::kAirports[best_idx].ident, out_len);
  return out_icao[0] != '\0';
}

bool fetchTemperatureFromAviationMetar(double lat, double lon, float* out_temperature) {
  char icao[8] = {0};
  if (!nearestAirportIcao(lat, lon, icao, sizeof(icao))) {
    return false;
  }

  String url = "https://aviationweather.gov/api/data/metar?ids=" + String(icao) +
               "&format=json";

  services::PersistentStorageLock lock;
  WiFiClientSecure client;
  client.setInsecure();
  client.setTimeout(kRequestTimeoutMs);
  client.setHandshakeTimeout(kTlsHandshakeTimeoutSec);

  HTTPClient http;
  if (!http.begin(client, url)) {
    return false;
  }

  http.addHeader("Accept", "application/json");
  http.addHeader("Accept-Encoding", "identity");
  http.setUserAgent("ESP32-Plane-Radar/1.0");
  http.setReuse(false);
  http.setConnectTimeout(kConnectTimeoutMs);
  http.setTimeout(kRequestTimeoutMs);

  const int code = http.GET();
  if (code != HTTP_CODE_OK) {
    PR_SERIAL.printf("weather: aviation METAR HTTP %d (%s)\n", code, icao);
    http.end();
    return false;
  }

  JsonDocument filter;
  filter[0]["temp"] = true;

  JsonDocument doc;
  const DeserializationError err =
      deserializeJson(doc, *http.getStreamPtr(), DeserializationOption::Filter(filter));
  http.end();

  if (err) {
    PR_SERIAL.printf("weather: aviation METAR JSON parse error (%s): %s\n", icao,
                  err.c_str());
    return false;
  }

  float temp_c = NAN;
  if (!parseTemperatureVariant(doc[0]["temp"], &temp_c)) {
    PR_SERIAL.printf("weather: aviation METAR missing temp (%s)\n", icao);
    return false;
  }

  *out_temperature = (s_temperature_unit == TemperatureUnit::kCelsius)
                         ? temp_c
                         : (temp_c * 9.0f / 5.0f) + 32.0f;
  PR_SERIAL.printf("weather: aviation METAR station %s -> %.1f%s\n", icao,
                static_cast<double>(*out_temperature), unitCode(s_temperature_unit));
  return true;
}

bool fetchTemperature(double lat, double lon) {
  if (WiFi.status() != WL_CONNECTED) {
    return false;
  }

  PR_SERIAL.printf("weather: requesting temperature for %.4f, %.4f (%s)\n", lat,
                lon, unitCode(s_temperature_unit));

  float temperature = NAN;
  ForecastData fresh_forecast{};
  const bool open_meteo_ok =
      fetchTemperatureFromOpenMeteo(lat, lon, &temperature, &fresh_forecast);
  if (open_meteo_ok) {
    s_forecast_data = fresh_forecast;
    s_has_forecast = fresh_forecast.valid;
  }

  if (!open_meteo_ok) {
    PR_SERIAL.println("weather: open-meteo failed, trying wttr.in fallback");
    if (!fetchTemperatureFromWttr(lat, lon, &temperature)) {
      PR_SERIAL.println("weather: wttr.in fallback failed, trying METAR fallback");
      if (!fetchTemperatureFromAviationMetar(lat, lon, &temperature)) {
        PR_SERIAL.println("weather: METAR fallback failed");
        return false;
      }
    }
  }

  if (!std::isfinite(temperature)) {
    PR_SERIAL.println("weather: missing current temperature");
    return false;
  }

  snprintf(s_temperature_label, sizeof(s_temperature_label), "%d%s",
           static_cast<int>(lroundf(temperature)), unitCode(s_temperature_unit));
  s_has_temperature = true;
  s_last_lat = lat;
  s_last_lon = lon;
  s_last_success_ms = millis();
  PR_SERIAL.printf("weather: %.4f, %.4f -> %s\n", lat, lon, s_temperature_label);
  return true;
}

void briefingMetarTask(void* /*arg*/) {
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    char icao[5];
    strlcpy(icao, s_briefing_metar_request, sizeof(icao));
    fetchBriefingMetarNow(icao);
    s_briefing_metar_pending = false;
  }
}

}  // namespace

void init() {
  loadTemperatureUnit();
  clearCachedTemperature();
  clearCachedForecast();
  s_last_lat = NAN;
  s_last_lon = NAN;
  s_last_attempt_ms = 0;
  s_last_success_ms = 0;
  if (s_briefing_metar_mutex == nullptr) {
    s_briefing_metar_mutex = xSemaphoreCreateMutex();
  }
  if (s_briefing_metar_task == nullptr) {
    xTaskCreatePinnedToCore(briefingMetarTask, "metar_brief", 16384, nullptr, 1,
                            &s_briefing_metar_task, 0);
  }
}

void invalidate() {
  clearCachedTemperature();
  clearCachedForecast();
  s_last_lat = NAN;
  s_last_lon = NAN;
  s_last_attempt_ms = 0;
  s_last_success_ms = 0;
}

void poll() {
  if (WiFi.status() != WL_CONNECTED) {
    return;
  }

  const double lat = services::location::lat();
  const double lon = services::location::lon();
  const bool moved = locationChanged(lat, lon);
  if (moved) {
    clearCachedTemperature();
  }

  const unsigned long now_ms = millis();
  const unsigned long interval_ms = s_has_temperature ? kFetchIntervalMs : kRetryIntervalMs;
  if (!moved && s_last_attempt_ms != 0 &&
      static_cast<unsigned long>(now_ms - s_last_attempt_ms) < interval_ms) {
    return;
  }

  s_last_attempt_ms = now_ms;
  if (!fetchTemperature(lat, lon) && moved) {
    s_last_lat = lat;
    s_last_lon = lon;
  }
}

void pollNow() {
  s_last_attempt_ms = 0;
  poll();
}

bool hasTemperature() { return s_has_temperature; }

const char* temperatureLabel() { return s_temperature_label; }

uint32_t weatherAgeSeconds() {
  return s_last_success_ms == 0 ? 0 : (millis() - s_last_success_ms) / 1000UL;
}

void setBriefingMetar(const char* decoded) {
  strlcpy(s_briefing_metar_decoded, decoded != nullptr ? decoded : "",
          sizeof(s_briefing_metar_decoded));
}

const char* briefingMetarDecoded() { return s_briefing_metar_decoded; }

const char* briefingMetarRaw() {
  if (s_briefing_metar_mutex != nullptr) {
    if (xSemaphoreTake(s_briefing_metar_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
      const char* result = s_briefing_metar_raw[0] != '\0' ? s_briefing_metar_raw : "";
      xSemaphoreGive(s_briefing_metar_mutex);
      return result;
    }
  }
  return s_briefing_metar_raw;
}

const char* briefingMetarAirport() {
  if (s_briefing_metar_mutex != nullptr) {
    if (xSemaphoreTake(s_briefing_metar_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
      const char* result = s_briefing_metar_airport[0] != '\0' ? s_briefing_metar_airport : "";
      xSemaphoreGive(s_briefing_metar_mutex);
      return result;
    }
  }
  return s_briefing_metar_airport;
}

uint32_t briefingMetarObsUnix() {
  if (s_briefing_metar_mutex != nullptr) {
    if (xSemaphoreTake(s_briefing_metar_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
      uint32_t result = s_briefing_metar_obs_unix;
      xSemaphoreGive(s_briefing_metar_mutex);
      return result;
    }
  }
  return s_briefing_metar_obs_unix;
}

unsigned long briefingMetarFetchMs() {
  if (s_briefing_metar_mutex != nullptr) {
    if (xSemaphoreTake(s_briefing_metar_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
      unsigned long result = s_briefing_metar_fetch_ms;
      xSemaphoreGive(s_briefing_metar_mutex);
      return result;
    }
  }
  return s_briefing_metar_fetch_ms;
}

bool briefingMetarPending() { return s_briefing_metar_pending; }

void requestBriefingMetar(const char* icao) {
  if (icao == nullptr || strlen(icao) != 4 || s_briefing_metar_task == nullptr) {
    return;
  }
  if (s_briefing_metar_pending) {
    return;
  }
  // Throttle to 5 minutes minimum between refreshes
  const unsigned long now_ms = millis();
  const unsigned long elapsed_ms = now_ms - s_briefing_metar_fetch_ms;
  if (s_briefing_metar_fetch_ms != 0 && elapsed_ms < 5UL * 60UL * 1000UL) {
    return;
  }
  if (s_briefing_metar_mutex != nullptr) {
    if (xSemaphoreTake(s_briefing_metar_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
      strlcpy(s_briefing_metar_request, icao, sizeof(s_briefing_metar_request));
      xSemaphoreGive(s_briefing_metar_mutex);
    }
  }
  s_briefing_metar_pending = true;
  xTaskNotifyGive(s_briefing_metar_task);
}

bool fetchBriefingMetarNow(const char* icao) {
  if (s_briefing_metar_mutex != nullptr) {
    if (xSemaphoreTake(s_briefing_metar_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
      return false;  // Couldn't acquire lock
    }
  }
  
  s_briefing_metar_raw[0] = '\0';
  s_briefing_metar_decoded[0] = '\0';
  s_briefing_metar_obs_unix = 0;
  s_briefing_metar_airport[0] = '\0';
  
  if (s_briefing_metar_mutex != nullptr) {
    xSemaphoreGive(s_briefing_metar_mutex);
  }
  
  if (icao == nullptr || strlen(icao) != 4 || WiFi.status() != WL_CONNECTED) {
    return false;
  }
  services::PersistentStorageLock lock;
  WiFiClientSecure client;
  client.setInsecure();
  client.setTimeout(kRequestTimeoutMs);
  client.setHandshakeTimeout(kTlsHandshakeTimeoutSec);
  HTTPClient http;
  const String url = String("https://aviationweather.gov/api/data/metar?ids=") +
                     icao + "&format=json";
  if (!http.begin(client, url)) {
    return false;
  }
  http.addHeader("Accept", "application/json");
  http.addHeader("Accept-Encoding", "identity");
  http.setConnectTimeout(kConnectTimeoutMs);
  http.setTimeout(kRequestTimeoutMs);
  const int code = http.GET();
  if (code != HTTP_CODE_OK) {
    http.end();
    return false;
  }
  JsonDocument filter;
  filter[0]["rawOb"] = true;
  filter[0]["obsTime"] = true;
  filter[0]["wdir"] = true;
  filter[0]["wspd"] = true;
  filter[0]["visib"] = true;
  filter[0]["temp"] = true;
  filter[0]["dewp"] = true;
  filter[0]["altim"] = true;
  filter[0]["fltCat"] = true;
  JsonDocument doc;
  const DeserializationError error = deserializeJson(
      doc, *http.getStreamPtr(), DeserializationOption::Filter(filter));
  http.end();
  if (error || !doc[0]["rawOb"].is<const char*>()) {
    return false;
  }
  strlcpy(s_briefing_metar_raw, doc[0]["rawOb"].as<const char*>(),
          sizeof(s_briefing_metar_raw));
  const JsonObject report = doc[0].as<JsonObject>();
  const int wind_direction = report["wdir"] | 0;
  const int wind_speed = report["wspd"] | 0;
  const float temperature_c = report["temp"] | NAN;
  const float dewpoint_c = report["dewp"] | NAN;
  const float altimeter_hpa = report["altim"] | NAN;
  const float temperature_f = temperature_c * 9.0f / 5.0f + 32.0f;
  const float dewpoint_f = dewpoint_c * 9.0f / 5.0f + 32.0f;
  const float altimeter_inhg = altimeter_hpa * 0.029529983f;

  // Keep each line short so it also fits inside the round 480x480 panel.
  char wind_line[48];
  if (wind_speed <= 0) {
    strlcpy(wind_line, "Wind calm", sizeof(wind_line));
  } else if (wind_direction == 0) {
    snprintf(wind_line, sizeof(wind_line), "Wind VRB at %d kt", wind_speed);
  } else {
    snprintf(wind_line, sizeof(wind_line), "Wind %03d at %d kt", wind_direction,
             wind_speed);
  }
  char temp_line[48];
  if (std::isnan(temperature_c) || std::isnan(dewpoint_c)) {
    strlcpy(temp_line, "Temp --F / Dew --F", sizeof(temp_line));
  } else {
    snprintf(temp_line, sizeof(temp_line), "Temp %.0fF / Dew %.0fF",
             static_cast<double>(temperature_f), static_cast<double>(dewpoint_f));
  }
  char altimeter_line[48];
  if (std::isnan(altimeter_hpa)) {
    strlcpy(altimeter_line, "Altimeter --", sizeof(altimeter_line));
  } else {
    snprintf(altimeter_line, sizeof(altimeter_line), "Altimeter %.2f inHg",
             static_cast<double>(altimeter_inhg));
  }
  snprintf(s_briefing_metar_decoded, sizeof(s_briefing_metar_decoded),
           "%s\nVisibility %s SM\n%s\n%s\nCategory %s", wind_line,
           report["visib"] | "--", temp_line, altimeter_line,
           report["fltCat"] | "Unknown");
  
  // Write results with mutex protection
  if (s_briefing_metar_mutex != nullptr) {
    if (xSemaphoreTake(s_briefing_metar_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
      s_briefing_metar_obs_unix = doc[0]["obsTime"] | 0;
      s_briefing_metar_fetch_ms = millis();
      strlcpy(s_briefing_metar_airport, icao, sizeof(s_briefing_metar_airport));
      xSemaphoreGive(s_briefing_metar_mutex);
    }
  } else {
    s_briefing_metar_obs_unix = doc[0]["obsTime"] | 0;
    s_briefing_metar_fetch_ms = millis();
    strlcpy(s_briefing_metar_airport, icao, sizeof(s_briefing_metar_airport));
  }
  return true;
}

TemperatureUnit temperatureUnit() { return s_temperature_unit; }

const char* temperatureUnitCode() { return unitCode(s_temperature_unit); }

bool hasForecast() { return s_has_forecast; }

const ForecastData& forecast() { return s_forecast_data; }

bool fetchForecastForLocation(double latitude, double longitude,
                              ForecastData* out_forecast,
                              bool (*cancelled)()) {
  if (out_forecast == nullptr || WiFi.status() != WL_CONNECTED ||
      !std::isfinite(latitude) || !std::isfinite(longitude) ||
      latitude < -90.0 || latitude > 90.0 ||
      longitude < -180.0 || longitude > 180.0) {
    return false;
  }
  float temperature = NAN;
  return fetchTemperatureFromOpenMeteo(latitude, longitude, &temperature,
                                       out_forecast, cancelled);
}

void saveTemperatureUnitFromPortal(const char* unit_value) {
  if (unit_value != nullptr && (unit_value[0] == 'C' || unit_value[0] == 'c') &&
      unit_value[1] == '\0') {
    s_temperature_unit = TemperatureUnit::kCelsius;
  } else {
    s_temperature_unit = TemperatureUnit::kFahrenheit;
  }
  saveTemperatureUnit();
  invalidate();
  PR_SERIAL.printf("weather: temperature unit %s\n", unitCode(s_temperature_unit));
}

}  // namespace services::weather