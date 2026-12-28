#include <cassert>

#include "ui/aircraft_tag_layout.h"

int main() {
  using namespace ui::radar;

  const AircraftMarkerBounds markers[] = {{100, 100, 12}, {180, 100, 12}};
  assert(countMarkerOverlaps(89, 90, 150, 110, markers, 2) == 1);
  assert(countMarkerOverlaps(168, 90, 220, 110, markers, 2) == 1);
  assert(countMarkerOverlaps(113, 90, 167, 110, markers, 2) == 0);
  assert(countMarkerOverlaps(90, 90, 200, 110, markers, 2) == 2);

  TagPlacementScore over_marker{};
  over_marker.marker_overlap_hits = 1;
  over_marker.distance_sq = 10000;
  TagPlacementScore clear_marker{};
  clear_marker.tag_overlap_hits = 1;
  clear_marker.distance_sq = 10000;
  assert(isBetterTagPlacementScore(clear_marker, over_marker));
  assert(!isBetterTagPlacementScore(over_marker, clear_marker));

  TagPlacementScore fewer_markers{};
  fewer_markers.marker_overlap_hits = 1;
  TagPlacementScore more_markers{};
  more_markers.marker_overlap_hits = 2;
  assert(isBetterTagPlacementScore(fewer_markers, more_markers));

  TagPlacementScore short_leader{};
  short_leader.distance_sq = 100;
  short_leader.marker_overlap_hits = 1;
  TagPlacementScore long_clear_leader{};
  long_clear_leader.distance_sq = 10000;
  long_clear_leader.marker_overlap_hits = 0;
  assert(isBetterTagPlacementScore(short_leader, long_clear_leader));

  assert(typeSpeedGap(0, 28, 8) == 8);
  assert(typeSpeedGap(11, 28, 8) == 11);
  assert(typeSpeedGap(0, 48, 8) == 12);

  const TypeSpeedPositions centered = typeSpeedPositions(200, 40, 50, 8, true, false);
  assert(centered.speed_x - (centered.type_x + 40) == 8);
  const TypeSpeedPositions right = typeSpeedPositions(200, 40, 50, 8, false, true);
  assert(right.speed_x - (right.type_x + 40) == 8);
  const TypeSpeedPositions left = typeSpeedPositions(200, 40, 50, 8, false, false);
  assert((left.speed_x - 50) - left.type_x == 8);
}
