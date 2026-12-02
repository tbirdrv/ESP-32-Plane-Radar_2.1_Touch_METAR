#pragma once

#include <cstdint>

namespace hardware::touch {

enum class SwipeGesture : uint8_t {
  kNone = 0,
  kLeft,
  kRight,
  kUp,
  kDown,
};

struct Point {
  uint16_t x;
  uint16_t y;
};

void init();

/** Reports current touch-down state and latest coordinates when down. */
bool readState(Point* out, bool* is_down);

/** Returns true once for each new touch-down edge. */
bool readTap(Point* out);

/** Returns true once when a swipe gesture is recognized on touch release. */
bool readSwipe(SwipeGesture* out);

}  // namespace hardware::touch