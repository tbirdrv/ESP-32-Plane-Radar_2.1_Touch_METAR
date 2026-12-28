#pragma once

#include <cstddef>
#include <cstdint>

namespace ui::radar {

constexpr int kFlipDigitWidth = 76;
constexpr int kFlipDigitHeight = 200;
constexpr std::size_t kFlipDigitCount = 10;
constexpr std::size_t kFlipDigitHeaderBytes = (kFlipDigitCount + 1) * 4;
constexpr uint32_t kFlipSlotFirstMs = 3800;
constexpr uint32_t kFlipSlotStaggerMs = 400;
constexpr uint32_t kFlipSlotTotalMs = kFlipSlotFirstMs + 3 * kFlipSlotStaggerMs;

struct FlipClockSlotFrame {
  bool rolling;
  uint8_t digit;
  uint8_t next_digit;
  float offset;
};

inline FlipClockSlotFrame flipClockSlotFrame(uint32_t elapsed, unsigned tile,
                                             uint8_t target_digit) {
  const uint32_t duration = kFlipSlotFirstMs + tile * kFlipSlotStaggerMs;
  if (elapsed >= duration) {
    return {false, target_digit, static_cast<uint8_t>((target_digit + 1) % 10), 0.0f};
  }
  const float progress = static_cast<float>(elapsed) / duration;
  const float phase = 10.0f * progress * (2.0f - progress);
  const unsigned steps = static_cast<unsigned>(phase);
  if (steps >= 10) {
    return {false, target_digit, static_cast<uint8_t>((target_digit + 1) % 10), 0.0f};
  }
  const uint8_t digit = (target_digit + steps) % 10;
  return {true, digit, static_cast<uint8_t>((digit + 1) % 10), phase - steps};
}

inline void flipClockDateDigits(int month, int day, char (&digits)[4]) {
  digits[0] = month < 10 ? ' ' : static_cast<char>('0' + month / 10);
  digits[1] = static_cast<char>('0' + month % 10);
  digits[2] = static_cast<char>('0' + day / 10);
  digits[3] = static_cast<char>('0' + day % 10);
}

inline uint32_t flipDigitOffset(const uint8_t* data, std::size_t index) {
  const uint8_t* p = data + index * 4;
  return static_cast<uint32_t>(p[0]) |
         (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}

inline bool validateFlipDigits(const uint8_t* data, std::size_t size) {
  if (data == nullptr || size < kFlipDigitHeaderBytes ||
      flipDigitOffset(data, 0) != kFlipDigitHeaderBytes ||
      flipDigitOffset(data, kFlipDigitCount) != size) {
    return false;
  }
  for (std::size_t digit = 0; digit < kFlipDigitCount; ++digit) {
    std::size_t pos = flipDigitOffset(data, digit);
    const std::size_t end = flipDigitOffset(data, digit + 1);
    if (pos > end || end > size) return false;
    for (int y = 0; y < kFlipDigitHeight; ++y) {
      int x = 0;
      while (x < kFlipDigitWidth) {
        if (pos >= end) return false;
        x += (data[pos++] & 0x0f) + 1;
      }
      if (x != kFlipDigitWidth) return false;
    }
    if (pos != end) return false;
  }
  return true;
}

template <typename DrawRun>
void forEachFlipDigitRun(const uint8_t* data, unsigned digit, DrawRun draw) {
  const uint8_t* p = data + flipDigitOffset(data, digit);
  for (int y = 0; y < kFlipDigitHeight; ++y) {
    for (int x = 0; x < kFlipDigitWidth;) {
      const uint8_t run = *p++;
      const int length = (run & 0x0f) + 1;
      const uint8_t alpha = run >> 4;
      if (alpha != 0) draw(x, y, length, alpha);
      x += length;
    }
  }
}

template <typename DrawRun>
void forEachScaledFlipDigitRun(const uint8_t* data, unsigned digit, int width,
                              int height, DrawRun draw) {
  forEachFlipDigitRun(data, digit, [&](int x, int y, int length, uint8_t alpha) {
    const int x0 = x * width / kFlipDigitWidth;
    const int x1 = (x + length) * width / kFlipDigitWidth;
    const int y0 = y * height / kFlipDigitHeight;
    const int y1 = (y + 1) * height / kFlipDigitHeight;
    if (x1 > x0 && y1 > y0) draw(x0, y0, x1 - x0, y1 - y0, alpha);
  });
}

}  // namespace ui::radar
