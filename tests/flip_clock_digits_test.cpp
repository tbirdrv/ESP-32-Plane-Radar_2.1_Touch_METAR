#include <cassert>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iterator>
#include <vector>

#include "ui/flip_clock_digits.h"
#include "ui/flip_clock_color.h"

int main() {
  using namespace ui::radar;

  uint32_t color = kDefaultFlipClockColor;
  assert(parseFlipClockColor("#aB12fF", 7, &color) && color == 0xab12ff);
  assert(parseFlipClockColor("#000000", 7, &color) && color == 0);
  assert(parseFlipClockColor("#ffffff", 7, &color) && color == 0xffffff);
  assert(!parseFlipClockColor(nullptr, 7, &color));
  assert(!parseFlipClockColor("#fffff", 6, &color));
  assert(!parseFlipClockColor("#ffffff0", 8, &color));
  assert(!parseFlipClockColor("#ffffff\0extra", 13, &color));
  assert(!parseFlipClockColor("ffffff", 6, &color));
  assert(!parseFlipClockColor("#fffffg", 7, &color));
  assert(!parseFlipClockColor("#ffffff", 7, nullptr));
  assert(color == 0xffffff);
  assert(blendFlipClockChannel(200, 50, 0) == 50);
  assert(blendFlipClockChannel(200, 50, 15) == 200);
  assert(blendFlipClockChannel(200, 50, 7) == 120);

  for (uint8_t target = 0; target < 10; ++target) {
    for (unsigned tile = 0; tile < 4; ++tile) {
      const uint32_t duration = kFlipSlotFirstMs + tile * kFlipSlotStaggerMs;
      const auto first = flipClockSlotFrame(0, tile, target);
      assert(first.rolling && first.digit == target && first.offset == 0.0f);
      float previous_phase = 0.0f;
      for (uint32_t elapsed = 0; elapsed < duration; elapsed += 70) {
        const auto frame = flipClockSlotFrame(elapsed, tile, target);
        assert(frame.rolling);
        assert(frame.next_digit == (frame.digit + 1) % 10);
        assert(frame.offset >= 0.0f && frame.offset < 1.0f);
        const float phase = (frame.digit + 10 - target) % 10 + frame.offset;
        assert(phase >= previous_phase);
        previous_phase = phase;
      }
      const auto settled = flipClockSlotFrame(duration, tile, target);
      assert(!settled.rolling && settled.digit == target && settled.offset == 0.0f);
    }
  }
  assert(kFlipSlotTotalMs == 5000);
  const uint32_t started_before_wrap = UINT32_MAX - 69;
  const uint32_t elapsed_across_wrap = uint32_t{70} - started_before_wrap;
  assert(flipClockSlotFrame(elapsed_across_wrap, 0, 9).digit == 9);
  assert(flipClockSlotFrame(0, 0, 9).next_digit == 0);

  char date[4];
  flipClockDateDigits(1, 1, date);
  assert(std::memcmp(date, " 101", 4) == 0);
  flipClockDateDigits(9, 30, date);
  assert(std::memcmp(date, " 930", 4) == 0);
  flipClockDateDigits(10, 1, date);
  assert(std::memcmp(date, "1001", 4) == 0);
  flipClockDateDigits(12, 31, date);
  assert(std::memcmp(date, "1231", 4) == 0);

  std::ifstream file("data/flip_clock_digits.bin", std::ios::binary);
  assert(file);
  const std::vector<uint8_t> data((std::istreambuf_iterator<char>(file)),
                                  std::istreambuf_iterator<char>());
  assert(validateFlipDigits(data.data(), data.size()));
  assert(!validateFlipDigits(data.data(), data.size() - 1));
  assert(!validateFlipDigits(nullptr, 0));

  for (unsigned digit = 0; digit < kFlipDigitCount; ++digit) {
    int coverage = 0;
    int antialiased = 0;
    forEachFlipDigitRun(data.data(), digit, [&](int x, int y, int length, uint8_t alpha) {
      assert(x >= 0 && x + length <= kFlipDigitWidth);
      assert(y >= 0 && y < kFlipDigitHeight);
      assert(alpha > 0 && alpha <= 15);
      coverage += length;
      if (alpha < 15) antialiased += length;
    });
    assert(coverage > 0);
    assert(antialiased > 0);

    uint8_t scaled[44][18] = {};
    forEachScaledFlipDigitRun(data.data(), digit, 18, 44,
                              [&](int x, int y, int width, int height, uint8_t alpha) {
      assert(x >= 0 && x + width <= 18);
      assert(y >= 0 && y + height <= 44);
      for (int row = y; row < y + height; ++row) {
        for (int col = x; col < x + width; ++col) scaled[row][col] = alpha;
      }
    });
    int scaled_coverage = 0;
    int scaled_antialiased = 0;
    for (const auto& row : scaled) {
      for (uint8_t alpha : row) {
        if (alpha > 0) ++scaled_coverage;
        if (alpha > 0 && alpha < 15) ++scaled_antialiased;
      }
    }
    assert(scaled_coverage > 20);
    assert(scaled_antialiased > 0);
  }

  std::vector<uint8_t> corrupted = data;
  corrupted[kFlipDigitHeaderBytes] =
      static_cast<uint8_t>((corrupted[kFlipDigitHeaderBytes] & 0xf0) | 0x0f);
  corrupted[kFlipDigitHeaderBytes + 1] = 0x0f;
  corrupted[kFlipDigitHeaderBytes + 2] = 0x0f;
  corrupted[kFlipDigitHeaderBytes + 3] = 0x0f;
  corrupted[kFlipDigitHeaderBytes + 4] = 0x0f;
  assert(!validateFlipDigits(corrupted.data(), corrupted.size()));
}
