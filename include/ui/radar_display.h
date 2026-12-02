#pragma once

namespace ui {

namespace radar {
enum class ViewMode { kRadar, kDetail, kSettings, kBriefing, kLocationPicker };

enum class SettingsMenuItem {
  kNone,
  kNightMode,
  kDisplayMode,
  kAlarm
};
}

/** Returns the current view mode (radar, detail, or settings). */
radar::ViewMode radarDisplayGetViewMode();

/** Handle touch on settings page; returns which menu item was tapped. */
radar::SettingsMenuItem radarDisplayHandleSettingsTouch(float tap_x, float tap_y);

/** Draw the static sonar/radar grid (black disc, green overlay, labels). */
void radarDisplayDraw();

/** Redraw aircraft only (blits cached grid; no full-screen clear). */
void radarDisplayRefreshAircraft();

/** Redraw whichever view is currently active (radar or detail). */
void radarDisplayRedrawCurrentView();

/** Handles a touch point; returns true if the display changed. */
bool radarDisplayHandleTouch(int x, int y);

/** Runs display-local timers such as the aircraft detail auto-close. */
bool radarDisplayTick();

/** In radar mode, updates only the moving second marker with minimal redraw. */
void radarDisplayTickSecondMarker();

/** While the clock view is visible and alarm is muted, updates the blue ring in real time. */
void radarDisplayTickMutedClockRing();

/** True when the clock view is currently being shown on-screen. */
bool radarDisplayIsClockVisible();

bool radarDisplayHasEmergency();

/** Select digital-clock weather page. forecast=true selects 3-day forecast. */
bool radarDisplaySelectWeatherPage(bool forecast);

/** True when forecast page is currently shown on digital clock. */
bool radarDisplayIsForecastPageVisible();

/** Briefly flash the range label for visual feedback after range changes. */
void radarDisplayTriggerRangeFlash();

/** Enter settings/configuration page. */
void radarDisplayEnterSettings();

/** Exit settings and return to radar view. */
void radarDisplayExitSettings();

/** Show a briefing for the active saved airport; tap to return to radar. */
void radarDisplayShowAirportBriefing();

/** Show saved locations and activate the tapped location. */
void radarDisplayShowLocationPicker();

/** Show `name` as a banner on the radar screen for ~10s (e.g. after picking a new location). */
void radarDisplayShowLocationNameOverlay(const char* name);

/** Set the emergency test hex code (e.g., "AA0000") or "" to clear. */
void radarDisplaySetEmergencyTestHex(const char* hex);

/** Get the current emergency test hex code (or "" if none). */
const char* radarDisplayGetEmergencyTestHex();

}  // namespace ui
