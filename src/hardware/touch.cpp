#include "hardware/touch.h"

#include <Arduino.h>
#include <Wire.h>

#include "config.h"
#include "hardware/lgfx_config.hpp"

namespace hardware::touch {
namespace {

bool s_ready = false;
bool s_was_down = false;
bool s_pending_tap = false;
Point s_pending_point = {0, 0};
unsigned long s_pending_since_ms = 0;

bool s_swipe_was_down = false;
bool s_swipe_tracking = false;
int16_t s_swipe_start_x = 0;
int16_t s_swipe_start_y = 0;
int16_t s_swipe_last_x = 0;
int16_t s_swipe_last_y = 0;
SwipeGesture s_pending_swipe = SwipeGesture::kNone;

// Once the finger has moved this far from the touch-down point, the current
// touch session can no longer resolve to a tap (it looks like a drag/swipe
// in progress), even if it later pauses within the tap jitter tolerance.
bool s_tap_cancelled_for_session = false;

// Long enough that a slow-starting swipe has time to accumulate enough
// movement to cancel tap confirmation (see s_tap_cancelled_for_session)
// before a stationary-looking touch-down is mistaken for a tap. Screens
// that close on any tap (Briefing, Locations) are especially sensitive to
// this race: too short a window lets an in-progress swipe register as a
// tap first and immediately close/reopen the screen.
constexpr unsigned long kTapConfirmMs = 70;
constexpr uint16_t kTapConfirmJitterPx = 22;
constexpr int kSwipeMinPx = 70;

bool writeRegister(uint8_t reg, uint8_t value) {
  Wire.beginTransmission(config::kTouchI2cAddress);
  Wire.write(reg);
  Wire.write(value);
  return Wire.endTransmission() == 0;
}

bool readRegisters(uint8_t reg, uint8_t* data, size_t len) {
  Wire.beginTransmission(config::kTouchI2cAddress);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) {
    return false;
  }

  const uint8_t requested =
      Wire.requestFrom(config::kTouchI2cAddress, static_cast<uint8_t>(len));
  if (requested != len) {
    while (Wire.available() > 0) {
      Wire.read();
    }
    return false;
  }

  for (size_t i = 0; i < len; ++i) {
    data[i] = static_cast<uint8_t>(Wire.read());
  }
  return true;
}

uint16_t clampToDisplay(uint16_t v, int max_value) {
  if (v >= static_cast<uint16_t>(max_value)) {
    return static_cast<uint16_t>(max_value - 1);
  }
  return v;
}

bool readStateInternal(Point* out, bool* is_down) {
  if (!s_ready || out == nullptr || is_down == nullptr) {
    return false;
  }

  uint8_t buf[6] = {};
  if (!readRegisters(config::kTouchReadReg, buf, sizeof(buf))) {
    *is_down = false;
    return false;
  }

  const uint8_t points = buf[1];
  const bool down = points > 0;
  *is_down = down;
  if (!down) {
    return true;
  }

  const uint16_t raw_x =
      static_cast<uint16_t>(((buf[2] & 0x0F) << 8) | buf[3]);
  const uint16_t raw_y =
      static_cast<uint16_t>(((buf[4] & 0x0F) << 8) | buf[5]);

  out->x = clampToDisplay(raw_x, config::kDisplayWidth);
  out->y = clampToDisplay(raw_y, config::kDisplayHeight);
  return true;
}

void updateSwipeTracker(const Point& p, bool down) {
  if (down && !s_swipe_was_down) {
    s_swipe_start_x = static_cast<int16_t>(p.x);
    s_swipe_start_y = static_cast<int16_t>(p.y);
    s_swipe_last_x = s_swipe_start_x;
    s_swipe_last_y = s_swipe_start_y;
    s_swipe_tracking = true;
  } else if (down && s_swipe_tracking) {
    s_swipe_last_x = static_cast<int16_t>(p.x);
    s_swipe_last_y = static_cast<int16_t>(p.y);
  } else if (!down && s_swipe_was_down && s_swipe_tracking) {
    const int dx = static_cast<int>(s_swipe_last_x) - static_cast<int>(s_swipe_start_x);
    const int dy = static_cast<int>(s_swipe_last_y) - static_cast<int>(s_swipe_start_y);
    const int adx = dx < 0 ? -dx : dx;
    const int ady = dy < 0 ? -dy : dy;

    if (dx <= -kSwipeMinPx && ady * 2 < adx) {
      s_pending_swipe = SwipeGesture::kLeft;
    } else if (dx >= kSwipeMinPx && ady * 2 < adx) {
      s_pending_swipe = SwipeGesture::kRight;
    } else if (dy <= -kSwipeMinPx && adx * 2 < ady) {
      s_pending_swipe = SwipeGesture::kUp;
    } else if (dy >= kSwipeMinPx && adx * 2 < ady) {
      s_pending_swipe = SwipeGesture::kDown;
    }
    s_swipe_tracking = false;
  }

  s_swipe_was_down = down;
}

}  // namespace

void init() {
  pinMode(static_cast<uint8_t>(config::kTouchIntPin), INPUT_PULLUP);

  waveshare_s3touch::tcaSet(config::kTca9554TouchResetPin, false);
  delay(10);
  waveshare_s3touch::tcaSet(config::kTca9554TouchResetPin, true);
  delay(50);

  s_ready = writeRegister(config::kTouchDisableAutoSleepReg, 0xFF);
  s_was_down = false;
  s_swipe_was_down = false;
  s_swipe_tracking = false;
  s_pending_swipe = SwipeGesture::kNone;
  s_pending_tap = false;
  s_pending_since_ms = 0;
  s_tap_cancelled_for_session = false;
  PR_SERIAL.printf("touch: CST820 %s\n", s_ready ? "ready" : "not responding");
}

bool readTap(Point* out) {
  if (out == nullptr) {
    return false;
  }

  bool down = false;
  if (!readStateInternal(out, &down)) {
    s_was_down = false;
    s_swipe_was_down = false;
    s_swipe_tracking = false;
    s_pending_tap = false;
    s_tap_cancelled_for_session = false;
    return false;
  }

  updateSwipeTracker(*out, down);

  if (!down) {
    s_was_down = false;
    s_pending_tap = false;
    s_tap_cancelled_for_session = false;
    return false;
  }

  if (s_was_down) {
    return false;
  }

  // Cancel tap confirmation for the rest of this touch-down session once
  // total movement from the touch-down point looks like a swipe/drag start,
  // so swiping over an aircraft doesn't also open its detail panel.
  if (s_swipe_tracking) {
    const int total_dx = static_cast<int>(out->x) - static_cast<int>(s_swipe_start_x);
    const int total_dy = static_cast<int>(out->y) - static_cast<int>(s_swipe_start_y);
    const uint32_t total_dist_sq =
        static_cast<uint32_t>(total_dx * total_dx + total_dy * total_dy);
    const uint32_t cancel_jitter_sq =
        static_cast<uint32_t>(kTapConfirmJitterPx) * kTapConfirmJitterPx;
    if (total_dist_sq > cancel_jitter_sq) {
      s_tap_cancelled_for_session = true;
    }
  }
  if (s_tap_cancelled_for_session) {
    s_pending_tap = false;
    return false;
  }

  // Confirm a new tap with a second stable sample to reject brief noise spikes.
  if (!s_pending_tap) {
    s_pending_tap = true;
    s_pending_point = *out;
    s_pending_since_ms = millis();
    return false;
  }

  const unsigned long now = millis();
  if (now - s_pending_since_ms < kTapConfirmMs) {
    return false;
  }

  const int dx = static_cast<int>(out->x) - static_cast<int>(s_pending_point.x);
  const int dy = static_cast<int>(out->y) - static_cast<int>(s_pending_point.y);
  const uint32_t dist_sq = static_cast<uint32_t>(dx * dx + dy * dy);
  const uint32_t jitter_sq =
      static_cast<uint32_t>(kTapConfirmJitterPx) * kTapConfirmJitterPx;
  if (dist_sq > jitter_sq) {
    // Treat large jumps as unstable noise; restart confirmation window.
    s_pending_point = *out;
    s_pending_since_ms = now;
    return false;
  }

  s_was_down = true;
  s_pending_tap = false;
  return true;
}

bool readState(Point* out, bool* is_down) {
  if (!readStateInternal(out, is_down)) {
    s_swipe_was_down = false;
    s_swipe_tracking = false;
    return false;
  }
  updateSwipeTracker(*out, *is_down);
  return true;
}

bool readSwipe(SwipeGesture* out) {
  if (out == nullptr) {
    return false;
  }
  if (s_pending_swipe == SwipeGesture::kNone) {
    return false;
  }
  *out = s_pending_swipe;
  s_pending_swipe = SwipeGesture::kNone;
  return true;
}

}  // namespace hardware::touch