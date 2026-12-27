#pragma once

#include <LovyanGFX.hpp>

#include "ui/airport_label_layout.h"

namespace ui::runway {

void drawLargeAirportRunways(lgfx::LGFXBase& gfx, const LabelRect* center_label = nullptr);

}  // namespace ui::runway
