"use strict";

const $ = (id) => document.getElementById(id);
const statusEl = $("status");
const kmPerMile = 1.609344;

function setStatus(msg, ok) {
  statusEl.textContent = msg || "";
  statusEl.className = "status" + (ok === false ? " err" : ok === true ? " ok" : "");
}

function currentModeFromFlags(clockOnly, radarOnly, displayMode) {
  if (["auto", "clock", "radar", "metar", "radarMetar"].includes(displayMode)) {
    return displayMode;
  }
  if (radarOnly) return "radar";
  if (clockOnly) return "clock";
  return "auto";
}

function applyMode(mode) {
  for (const option of document.querySelectorAll('input[name="displayMode"]')) {
    option.checked = option.value === mode;
  }
  const clockWindow = $("clockWindowSec");
  const clockWindowLabel = document.querySelector('label[for="clockWindowSec"]');
  clockWindow.disabled = mode !== "auto";
  if (clockWindowLabel) {
    clockWindowLabel.classList.toggle("disabled", mode !== "auto");
  }
}

function applyNightMode(enabled) {
  const controls = $("nightModeControls");
  const startInput = $("nightModeStart");
  const endInput = $("nightModeEnd");
  if (controls) {
    controls.style.display = enabled ? "block" : "none";
    startInput.disabled = !enabled;
    endInput.disabled = !enabled;
  }
}

function applyAlarm(enabled) {
  const controls = $("alarmControls");
  const timeInput = $("alarmTime");
  if (controls) {
    controls.style.display = enabled ? "block" : "none";
    timeInput.disabled = !enabled;
  }
}

function applyClockStyle(hasTimeFormat, showsTemperature) {
  $("clockSweepText").textContent = $("clockStyleFlip").checked
    ? "Show seconds"
    : "Sweep second hand";
  const clock24Hour = $("clock24Hour");
  const clock24HourLabel = $("clock24HourLabel");
  const tempUnit = $("tempUnit");
  const tempUnitLabel = document.querySelector('label[for="tempUnit"]');
  clock24Hour.disabled = !hasTimeFormat;
  if (clock24HourLabel) {
    clock24HourLabel.classList.toggle("disabled", !hasTimeFormat);
  }
  if (tempUnit) {
    tempUnit.disabled = !showsTemperature;
  }
  if (tempUnitLabel) {
    tempUnitLabel.classList.toggle("disabled", !showsTemperature);
  }
}

function updateRangeOptionLabels(preferMiles) {
  const rangeSelect = $("rangeIndex");
  if (!rangeSelect) return;

  for (const option of rangeSelect.options) {
    const km = Number(option.dataset.km);
    if (!Number.isFinite(km)) continue;
    const miles = km / kmPerMile;
    const kmLabel = Math.abs(km - Math.round(km)) < 0.01 ? `${Math.round(km)}` : km.toFixed(1);
    const milesLabel = miles >= 10 ? miles.toFixed(1) : miles.toFixed(2);
    option.textContent = preferMiles
      ? `${milesLabel} mi`
      : `${kmLabel} km`;
  }
}

function showNearbyAirportsStatus(data) {
  const status = $("nearbyAirportsStatus");
  if (!data.showRunways || data.nearbyAirportsStatus === "disabled") {
    status.textContent = "";
  } else if (data.nearbyAirportsStatus === "ready") {
    status.textContent = `Nearby airport cache: ${data.nearbyAirportsCount} airports, ${data.nearbyRunwaysCount} runways.`;
  } else if (data.nearbyAirportsStatus === "error") {
    status.textContent = `Nearby airport lookup failed: ${data.nearbyAirportsError}. Retrying automatically; refresh this page to update status.`;
  } else {
    status.textContent = "Nearby airport lookup pending; refresh this page to update status.";
  }
}

async function load() {
  try {
    const r = await fetch("/api/radar");
    if (!r.ok) throw new Error("HTTP " + r.status);
    const d = await r.json();
    $("rlat").value = Number(d.lat).toFixed(6);
    $("rlon").value = Number(d.lon).toFixed(6);
    $("locationName").value = d.locationName || "";
    $("elevFt").value = Number(d.elevFt);
    $("rangeIndex").value = String(Number.isFinite(Number(d.rangeIndex)) ? Number(d.rangeIndex) : 1);
    $("useMiles").checked = !!d.useMiles;
    updateRangeOptionLabels($("useMiles").checked);
    $("showRunways").checked = !!d.showRunways;
    const airportMask = Number(d.airportCategoryMask || 0);
    $("airportPrivate").checked = !!(airportMask & 1);
    $("airportHeliport").checked = !!(airportMask & 2);
    $("airportSeaplane").checked = !!(airportMask & 4);
    $("airportTurf").checked = !!(airportMask & 8);
    showNearbyAirportsStatus(d);
    $("showGround").checked = !!d.showGround;
    $("clockWindowSec").value = Number(d.clockWindowSec || 0);
    $("clockSweep").checked = (d.clockSweep !== false);
    $("clockStyleFlip").checked = !!d.clockFlip;
    $("clockStyleDigital").checked = !!d.clockDigital && !d.clockFlip;
    $("clockStyleAnalog").checked = !d.clockDigital && !d.clockFlip;
    $("flipClockColor").value = d.flipClockColor || "#fafafa";
    $("clock24Hour").checked = (d.clock24Hour !== false);
    $("tempUnit").value = d.tempUnit || "F";
    applyClockStyle(!!d.clockDigital || !!d.clockFlip, !!d.clockDigital);
    $("radarSweep").checked = (d.radarSweep !== false);
    $("buzzerEnabled").checked = (d.buzzerEnabled !== false);
    $("nightModeEnabled").checked = !!d.nightModeEnabled;
    $("nightModeStart").value = d.nightModeStart || "22:00";
    $("nightModeEnd").value = d.nightModeEnd || "06:00";
    applyNightMode(!!d.nightModeEnabled);
    $("alarmEnabled").checked = !!d.alarmEnabled;
    $("alarmTime").value = d.alarmTime || "07:00";
    applyAlarm(!!d.alarmEnabled);
    applyMode(currentModeFromFlags(!!d.clockOnly, !!d.radarOnly, d.displayMode));
    $("flightHistoryEnabled").checked = (d.flightHistoryEnabled !== false);
    $("startupModeEnabled").checked = (d.startupModeEnabled !== false);
  } catch (e) {
    setStatus("Failed to load settings: " + e.message, false);
  }
}

async function save(ev) {
  ev.preventDefault();
  const selectedMode = document.querySelector('input[name="displayMode"]:checked');
  const mode = selectedMode ? selectedMode.value : "auto";
  const digitalClockSelected = $("clockStyleDigital").checked;
  const flipClockSelected = $("clockStyleFlip").checked;
  const body = {
    lat: parseFloat($("rlat").value),
    lon: parseFloat($("rlon").value),
    locationName: $("locationName").value,
    elevFt: parseInt($("elevFt").value, 10),
    rangeIndex: parseInt($("rangeIndex").value, 10),
    useMiles: $("useMiles").checked,
    showRunways: $("showRunways").checked,
    airportCategoryMask: ($("airportPrivate").checked ? 1 : 0) |
      ($("airportHeliport").checked ? 2 : 0) |
      ($("airportSeaplane").checked ? 4 : 0) |
      ($("airportTurf").checked ? 8 : 0),
    showGround: $("showGround").checked,
    clockWindowSec: parseInt($("clockWindowSec").value, 10),
    clockSweep: $("clockSweep").checked,
    clockDigital: digitalClockSelected,
    clockFlip: flipClockSelected,
    flipClockColor: $("flipClockColor").value,
    clock24Hour: (digitalClockSelected || flipClockSelected) ? $("clock24Hour").checked : false,
    tempUnit: $("tempUnit").value || "F",
    radarSweep: $("radarSweep").checked,
    buzzerEnabled: $("buzzerEnabled").checked,
    nightModeEnabled: $("nightModeEnabled").checked,
    nightModeStart: $("nightModeStart").value,
    nightModeEnd: $("nightModeEnd").value,
    alarmEnabled: $("alarmEnabled").checked,
    alarmTime: $("alarmTime").value,
    clockOnly: mode === "clock",
    radarOnly: mode === "radar",
    displayMode: mode,
    flightHistoryEnabled: $("flightHistoryEnabled").checked,
    startupModeEnabled: $("startupModeEnabled").checked
  };
  setStatus("Saving...");
  try {
    const r = await fetch("/api/radar", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify(body)
    });
    if (!r.ok) throw new Error("HTTP " + r.status);
    setStatus("Saved.", true);
    load();
  } catch (e) {
    setStatus("Save failed: " + e.message, false);
  }
}

$("modeAuto").addEventListener("change", () => applyMode("auto"));
$("modeClock").addEventListener("change", () => applyMode("clock"));
$("modeRadar").addEventListener("change", () => applyMode("radar"));
$("modeMetar").addEventListener("change", () => applyMode("metar"));
$("modeRadarMetar").addEventListener("change", () => applyMode("radarMetar"));
$("clockStyleAnalog").addEventListener("change", () => applyClockStyle(false, false));
$("clockStyleDigital").addEventListener("change", () => applyClockStyle(true, true));
$("clockStyleFlip").addEventListener("change", () => applyClockStyle(true, false));
$("useMiles").addEventListener("change", () => updateRangeOptionLabels($("useMiles").checked));
$("nightModeEnabled").addEventListener("change", (e) => applyNightMode(e.target.checked));
$("alarmEnabled").addEventListener("change", (e) => applyAlarm(e.target.checked));
$("radar-form").addEventListener("submit", save);
load();
