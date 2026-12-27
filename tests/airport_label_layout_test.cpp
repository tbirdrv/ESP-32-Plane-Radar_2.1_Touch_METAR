#include <cassert>

#include "ui/airport_label_layout.h"

int main() {
  using namespace ui::runway;
  LabelRect labels[2]{};
  assert(placeAirportLabel(50, 50, 16, 8, 50, 50, 48, labels, 0, &labels[0]));
  assert(placeAirportLabel(50, 50, 16, 8, 50, 50, 48, labels, 1, &labels[1]));
  assert(labels[0].x != labels[1].x || labels[0].y != labels[1].y);
  LabelRect result{};
  assert(!placeAirportLabel(-100, -100, 16, 8, 50, 50, 48, labels, 2, &result));
  LabelRect blocked{0, 0, 100, 100};
  assert(!placeAirportLabel(50, 50, 16, 8, 50, 50, 48, &blocked, 1, &result));

  const LabelSegment runways[] = {{20, 38, 80, 38}, {50, 25, 50, 75}};
  assert(segmentOverlapsLabel(runways[0], {40, 35, 20, 8}));
  assert(!segmentOverlapsLabel(runways[0], {40, 50, 20, 8}));
  assert(placeAirportLabel(50, 50, 16, 8, 50, 50, 48,
                           nullptr, 0, &result, runways, 2));
  assert(!segmentOverlapsLabel(runways[0], result));
  assert(!segmentOverlapsLabel(runways[1], result));
}
