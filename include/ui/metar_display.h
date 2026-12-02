#pragma once

namespace ui {

enum class MetarTouchAction {
  kIgnored,
  kHandled,
  kShowRadar,
  kOpenModeMenu,
};

/** Returns whether the current display mode is rendering a METAR page. */
bool metarDisplayShouldRender();

/** Draw the current METAR page in the round display's safe area. */
void metarDisplayDraw();

/** Advance timed METAR/radar pages and request periodic age refreshes. */
bool metarDisplayTick();

/** Handle the lower-arc pause, next, and menu touch zones. */
MetarTouchAction metarDisplayHandleTouch(int x, int y);

}  // namespace ui
