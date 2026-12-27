#pragma once

#include <cstddef>
#include <initializer_list>

namespace ui::runway {

struct LabelRect {
  int x;
  int y;
  int width;
  int height;
};

struct LabelSegment {
  int x0;
  int y0;
  int x1;
  int y1;
};

inline bool segmentOverlapsLabel(const LabelSegment& line, const LabelRect& rect) {
  const double left = rect.x - 3;
  const double right = rect.x + rect.width + 3;
  const double top = rect.y - 3;
  const double bottom = rect.y + rect.height + 3;
  const double dx = static_cast<double>(line.x1) - line.x0;
  const double dy = static_cast<double>(line.y1) - line.y0;
  const double p[] = {-dx, dx, -dy, dy};
  const double q[] = {line.x0 - left, right - line.x0,
                      line.y0 - top, bottom - line.y0};
  double t0 = 0;
  double t1 = 1;
  for (int i = 0; i < 4; ++i) {
    if (p[i] == 0) {
      if (q[i] < 0) return false;
      continue;
    }
    const double t = q[i] / p[i];
    if (p[i] < 0) {
      if (t > t1) return false;
      if (t > t0) t0 = t;
    } else {
      if (t < t0) return false;
      if (t < t1) t1 = t;
    }
  }
  return true;
}

inline bool placeAirportLabel(int x, int y, int width, int height,
                              int center_x, int center_y, int radius,
                              const LabelRect* placed, size_t count,
                              LabelRect* result,
                              const LabelSegment* segments = nullptr,
                              size_t segment_count = 0) {
  for (int gap : {4, 12, 24, 40}) {
    const int offsets[][2] = {
        {-width / 2, -height - gap}, {gap, gap}, {-width - gap, gap},
        {gap, -height - gap}, {-width - gap, -height - gap},
        {-width / 2, gap}, {gap, -height / 2}, {-width - gap, -height / 2}};
    for (const auto& offset : offsets) {
      LabelRect candidate{x + offset[0], y + offset[1], width, height};
      bool inside = true;
      for (int dx : {0, width - 1}) {
        for (int dy : {0, height - 1}) {
          const int cx = candidate.x + dx - center_x;
          const int cy = candidate.y + dy - center_y;
          if (cx * cx + cy * cy > radius * radius) inside = false;
        }
      }
      if (!inside) continue;
      bool overlap = false;
      for (size_t i = 0; i < count; ++i) {
        const LabelRect& other = placed[i];
        if (candidate.x < other.x + other.width + 2 &&
            candidate.x + candidate.width + 2 > other.x &&
            candidate.y < other.y + other.height + 2 &&
            candidate.y + candidate.height + 2 > other.y) {
          overlap = true;
          break;
        }
      }
      for (size_t i = 0; !overlap && i < segment_count; ++i) {
        overlap = segmentOverlapsLabel(segments[i], candidate);
      }
      if (!overlap) {
        *result = candidate;
        return true;
      }
    }
  }
  return false;
}

}  // namespace ui::runway
