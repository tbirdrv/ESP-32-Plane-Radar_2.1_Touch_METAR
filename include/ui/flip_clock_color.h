#pragma once

#include <cstddef>
#include <cstdint>

namespace ui::radar {

constexpr uint32_t kDefaultFlipClockColor = 0xfafafa;

inline bool parseFlipClockColor(const char* text, size_t length, uint32_t* color) {
  if (text == nullptr || color == nullptr || length != 7 || text[0] != '#') return false;
  uint32_t value = 0;
  for (int i = 1; i <= 6; ++i) {
    const char c = text[i];
    unsigned digit;
    if (c >= '0' && c <= '9') digit = c - '0';
    else if (c >= 'a' && c <= 'f') digit = c - 'a' + 10;
    else if (c >= 'A' && c <= 'F') digit = c - 'A' + 10;
    else return false;
    value = (value << 4) | digit;
  }
  *color = value;
  return true;
}

constexpr uint8_t blendFlipClockChannel(uint8_t foreground, uint8_t background,
                                        uint8_t alpha) {
  return (foreground * alpha + background * (15 - alpha) + 7) / 15;
}

}  // namespace ui::radar
