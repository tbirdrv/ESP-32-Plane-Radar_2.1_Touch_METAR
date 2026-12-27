#pragma once

#include <cstdint>
#include <cstring>
#include <limits>

namespace services::adsb::retry {

inline bool digits(const char* text, size_t count, unsigned* value) {
  unsigned result = 0;
  for (size_t i = 0; i < count; ++i) {
    if (text[i] < '0' || text[i] > '9') return false;
    result = result * 10 + static_cast<unsigned>(text[i] - '0');
  }
  *value = result;
  return true;
}

inline int monthNumber(const char* text) {
  constexpr const char* months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                    "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
  for (int i = 0; i < 12; ++i) {
    if (std::strncmp(text, months[i], 3) == 0) return i + 1;
  }
  return 0;
}

inline bool weekday(const char* text, size_t length, bool abbreviated) {
  constexpr const char* short_names[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
  constexpr const char* long_names[] = {"Sunday", "Monday", "Tuesday", "Wednesday",
                                       "Thursday", "Friday", "Saturday"};
  for (size_t i = 0; i < 7; ++i) {
    const char* name = abbreviated ? short_names[i] : long_names[i];
    if (std::strlen(name) == length && std::strncmp(text, name, length) == 0) return true;
  }
  return false;
}

inline bool leapYear(unsigned year) {
  return year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
}

inline uint64_t daysBeforeYear(unsigned year) {
  const uint64_t previous = year - 1;
  return previous * 365 + previous / 4 - previous / 100 + previous / 400;
}

// Parses delay-seconds and all three HTTP-date forms. Dates require a synced UTC clock.
inline bool parse(const char* value, bool clock_synced, uint64_t now_unix,
                  uint64_t* delay_seconds) {
  if (value == nullptr || delay_seconds == nullptr) return false;
  while (*value == ' ' || *value == '\t') ++value;
  size_t len = std::strlen(value);
  while (len > 0 && (value[len - 1] == ' ' || value[len - 1] == '\t')) --len;
  if (len == 0) return false;

  bool numeric = true;
  uint64_t seconds = 0;
  for (size_t i = 0; i < len; ++i) {
    if (value[i] < '0' || value[i] > '9') {
      numeric = false;
      break;
    }
    const unsigned digit = static_cast<unsigned>(value[i] - '0');
    const uint64_t max = std::numeric_limits<uint64_t>::max();
    seconds = seconds > (max - digit) / 10 ? max : seconds * 10 + digit;
  }
  if (numeric) {
    *delay_seconds = seconds;
    return true;
  }
  if (!clock_synced) return false;

  unsigned day = 0, year = 0, hour = 0, minute = 0, second = 0;
  int month = 0;
  if (len == 29 && weekday(value, 3, true) && value[3] == ',' && value[4] == ' ' &&
      value[7] == ' ' && value[11] == ' ' && value[16] == ' ' &&
      value[19] == ':' && value[22] == ':' && value[25] == ' ' &&
      std::strncmp(value + 26, "GMT", 3) == 0) {
    month = monthNumber(value + 8);
    if (!digits(value + 5, 2, &day) || !digits(value + 12, 4, &year) ||
        !digits(value + 17, 2, &hour) || !digits(value + 20, 2, &minute) ||
        !digits(value + 23, 2, &second)) return false;
  } else if (len == 24 && weekday(value, 3, true) && value[3] == ' ' &&
             value[7] == ' ' && value[10] == ' ' && value[13] == ':' &&
             value[16] == ':' && value[19] == ' ') {
    month = monthNumber(value + 4);
    if (value[8] == ' ') {
      if (!digits(value + 9, 1, &day)) return false;
    } else if (!digits(value + 8, 2, &day)) {
      return false;
    }
    if (!digits(value + 11, 2, &hour) || !digits(value + 14, 2, &minute) ||
        !digits(value + 17, 2, &second) || !digits(value + 20, 4, &year)) return false;
  } else {
    const char* comma = std::strchr(value, ',');
    if (comma == nullptr || !weekday(value, static_cast<size_t>(comma - value), false) ||
        comma[1] != ' ') return false;
    const char* date = comma + 2;
    if (static_cast<size_t>(date - value) + 22 != len || date[2] != '-' ||
        date[6] != '-' || date[9] != ' ' || date[12] != ':' || date[15] != ':' ||
        date[18] != ' ' || std::strncmp(date + 19, "GMT", 3) != 0) return false;
    unsigned short_year = 0;
    month = monthNumber(date + 3);
    if (!digits(date, 2, &day) || !digits(date + 7, 2, &short_year) ||
        !digits(date + 10, 2, &hour) || !digits(date + 13, 2, &minute) ||
        !digits(date + 16, 2, &second)) return false;
    unsigned current_year = 1970;
    while (current_year < 9999 &&
           (daysBeforeYear(current_year + 1) - daysBeforeYear(1970)) * 86400 <= now_unix) {
      ++current_year;
    }
    year = (current_year / 100) * 100 + short_year;
    bool more_than_50_years = year > current_year + 50;
    if (year == current_year + 50) {
      constexpr unsigned lengths[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
      uint64_t day_index = now_unix / 86400 -
          (daysBeforeYear(current_year) - daysBeforeYear(1970));
      unsigned current_month = 1;
      while (current_month < 12) {
        const unsigned length = lengths[current_month - 1] +
            (current_month == 2 && leapYear(current_year) ? 1U : 0U);
        if (day_index < length) break;
        day_index -= length;
        ++current_month;
      }
      const uint64_t date_key = (static_cast<uint64_t>(month) * 32 + day) * 86400 +
                                hour * 3600 + minute * 60 + second;
      const uint64_t now_key = (current_month * 32 + day_index + 1) * 86400 +
                               now_unix % 86400;
      more_than_50_years = date_key > now_key;
    }
    if (more_than_50_years) year -= 100;
  }

  constexpr unsigned month_days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  if (year < 1970 || month == 0 || day == 0 ||
      day > month_days[month - 1] + (month == 2 && leapYear(year) ? 1U : 0U) ||
      hour > 23 || minute > 59 || second > 59) return false;
  uint64_t days = daysBeforeYear(year) - daysBeforeYear(1970);
  for (int i = 1; i < month; ++i) {
    days += month_days[i - 1] + (i == 2 && leapYear(year) ? 1U : 0U);
  }
  days += day - 1;
  const uint64_t target = days * 86400 + hour * 3600 + minute * 60 + second;
  // The synced clock is rounded down to seconds; round the wait up.
  *delay_seconds = target > now_unix ? target - now_unix + 1 : 0;
  return true;
}

inline uint64_t deadlineMs(uint64_t now_ms, uint64_t delay_seconds) {
  const uint64_t max = std::numeric_limits<uint64_t>::max();
  return delay_seconds > (max - now_ms) / 1000 ? max : now_ms + delay_seconds * 1000;
}

inline uint64_t failureDeadlineMs(uint64_t now_ms, uint32_t backoff_ms,
                                  uint64_t retry_after_seconds) {
  const uint64_t max = std::numeric_limits<uint64_t>::max();
  const uint64_t backoff_deadline = backoff_ms > max - now_ms ? max : now_ms + backoff_ms;
  const uint64_t retry_deadline = deadlineMs(now_ms, retry_after_seconds);
  return retry_deadline > backoff_deadline ? retry_deadline : backoff_deadline;
}

}  // namespace services::adsb::retry
