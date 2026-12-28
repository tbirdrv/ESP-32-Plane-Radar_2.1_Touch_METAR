#pragma once

#include <algorithm>
#include <cstddef>

namespace ui::radar {

struct AircraftMarkerBounds {
  int x;
  int y;
  int half_extent;
};

inline bool tagOverlapsMarker(int left, int top, int right, int bottom,
                              const AircraftMarkerBounds& marker) {
  return right >= marker.x - marker.half_extent &&
         left <= marker.x + marker.half_extent &&
         bottom >= marker.y - marker.half_extent &&
         top <= marker.y + marker.half_extent;
}

inline int countMarkerOverlaps(int left, int top, int right, int bottom,
                               const AircraftMarkerBounds* markers, std::size_t count) {
  int overlaps = 0;
  for (std::size_t i = 0; i < count; ++i) {
    if (tagOverlapsMarker(left, top, right, bottom, markers[i])) ++overlaps;
  }
  return overlaps;
}

struct TagPlacementScore {
  int marker_overlap_hits = 0;
  int tag_overlap_hits = 0;
  int tag_overlap_area = 0;
  int distance_sq = 0;
  int direction_penalty = 0;
  int side_penalty = 0;
};

inline bool isBetterTagPlacementScore(const TagPlacementScore& candidate,
                                     const TagPlacementScore& current) {
  if (candidate.distance_sq != current.distance_sq) {
    return candidate.distance_sq < current.distance_sq;
  }
  if (candidate.marker_overlap_hits != current.marker_overlap_hits) {
    return candidate.marker_overlap_hits < current.marker_overlap_hits;
  }
  if (candidate.tag_overlap_hits != current.tag_overlap_hits) {
    return candidate.tag_overlap_hits < current.tag_overlap_hits;
  }
  if (candidate.tag_overlap_area != current.tag_overlap_area) {
    return candidate.tag_overlap_area < current.tag_overlap_area;
  }
  if (candidate.direction_penalty != current.direction_penalty) {
    return candidate.direction_penalty < current.direction_penalty;
  }
  return candidate.side_penalty < current.side_penalty;
}

inline int typeSpeedGap(int measured_space, int font_height, int minimum_gap) {
  return std::max(measured_space, std::max(font_height / 4, minimum_gap));
}

struct TypeSpeedPositions {
  int type_x;
  int speed_x;
};

inline TypeSpeedPositions typeSpeedPositions(int anchor_x, int type_width, int speed_width,
                                              int gap, bool centered, bool on_right) {
  if (centered) {
    const int left = anchor_x - (type_width + gap + speed_width) / 2;
    return {left, left + type_width + gap};
  }
  if (on_right) return {anchor_x, anchor_x + type_width + gap};
  return {anchor_x - speed_width - gap, anchor_x};
}

}  // namespace ui::radar
