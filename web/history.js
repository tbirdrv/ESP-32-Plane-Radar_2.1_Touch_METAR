"use strict";

const $ = (id) => document.getElementById(id);
const state = {
  offset: 0,
  limit: Number($("limit")?.value || 50),
  sort: $("sort")?.value || "lastSeen",
  dir: $("dir")?.value || "desc",
  q: "",
  callsign: "",
  hex: "",
  squawk: "",
};

const radarSettings = {
  loaded: false,
  lat: 0,
  lon: 0,
  locationName: "",
  elevFt: 0,
  rangeIndex: 0,
  useMiles: false,
  showRunways: false,
  showGround: false,
  clockWindowSec: 0,
  clockSweep: true,
  clockDigital: false,
  clockFlip: false,
  clock24Hour: true,
  tempUnit: "F",
  radarSweep: true,
  buzzerEnabled: true,
  flightHistoryEnabled: true,
  nightModeEnabled: false,
  nightModeStart: "22:00",
  nightModeEnd: "06:00",
  alarmEnabled: false,
  alarmTime: "07:00",
  clockOnly: false,
  radarOnly: false,
};

function syncUrlFromState() {
  const params = new URLSearchParams(window.location.search);
  if (state.callsign) {
    params.set("callsign", state.callsign);
  } else {
    params.delete("callsign");
  }
  const next = `${window.location.pathname}${params.toString() ? `?${params.toString()}` : ""}`;
  window.history.replaceState(null, "", next);
}

function applyCallsignFilter(callsign) {
  state.callsign = String(callsign || "").trim();
  const callsignInput = $("callsign");
  if (callsignInput) {
    callsignInput.value = state.callsign;
  }
  state.offset = 0;
  syncUrlFromState();
  loadHistory();
}

function initFiltersFromUrl() {
  const params = new URLSearchParams(window.location.search);
  const callsign = params.get("callsign");
  if (callsign) {
    state.callsign = callsign.trim();
    const callsignInput = $("callsign");
    if (callsignInput) {
      callsignInput.value = state.callsign;
    }
  }
}

function setStatus(msg, ok) {
  const statusEl = $("status");
  if (!statusEl) return;
  statusEl.textContent = msg || "";
  statusEl.className = "status" + (ok === false ? " err" : ok === true ? " ok" : "");
}

function setFlightHistoryState(enabled) {
  const el = $("flightHistoryState");
  if (!el) return;
  el.textContent = enabled ? "Status: active" : "Status: inactive";
}

function applyFlightHistoryEnabled(enabled) {
  const checkbox = $("flightHistoryEnabled");
  if (checkbox) {
    checkbox.checked = !!enabled;
  }
  setFlightHistoryState(!!enabled);
}

function buildRadarPostBody() {
  return {
    lat: radarSettings.lat,
    lon: radarSettings.lon,
    locationName: radarSettings.locationName,
    elevFt: radarSettings.elevFt,
    rangeIndex: radarSettings.rangeIndex,
    useMiles: radarSettings.useMiles,
    showRunways: radarSettings.showRunways,
    showGround: radarSettings.showGround,
    clockWindowSec: radarSettings.clockWindowSec,
    clockSweep: radarSettings.clockSweep,
    clockDigital: radarSettings.clockDigital,
    clockFlip: radarSettings.clockFlip,
    clock24Hour: radarSettings.clock24Hour,
    tempUnit: radarSettings.tempUnit,
    radarSweep: radarSettings.radarSweep,
    buzzerEnabled: radarSettings.buzzerEnabled,
    flightHistoryEnabled: radarSettings.flightHistoryEnabled,
    nightModeEnabled: radarSettings.nightModeEnabled,
    nightModeStart: radarSettings.nightModeStart,
    nightModeEnd: radarSettings.nightModeEnd,
    alarmEnabled: radarSettings.alarmEnabled,
    alarmTime: radarSettings.alarmTime,
    clockOnly: radarSettings.clockOnly,
    radarOnly: radarSettings.radarOnly,
  };
}

async function loadRadarSettings() {
  const r = await fetch("/api/radar");
  if (!r.ok) throw new Error(`HTTP ${r.status}`);
  const d = await r.json();
  radarSettings.loaded = true;
  radarSettings.lat = Number(d.lat || 0);
  radarSettings.lon = Number(d.lon || 0);
  radarSettings.locationName = d.locationName || "";
  radarSettings.elevFt = Number(d.elevFt || 0);
  radarSettings.rangeIndex = Number.isFinite(Number(d.rangeIndex)) ? Number(d.rangeIndex) : 0;
  radarSettings.useMiles = !!d.useMiles;
  radarSettings.showRunways = !!d.showRunways;
  radarSettings.showGround = !!d.showGround;
  radarSettings.clockWindowSec = Number(d.clockWindowSec || 0);
  radarSettings.clockSweep = (d.clockSweep !== false);
  radarSettings.clockDigital = !!d.clockDigital;
  radarSettings.clockFlip = !!d.clockFlip;
  radarSettings.clock24Hour = (d.clock24Hour !== false);
  radarSettings.tempUnit = d.tempUnit || "F";
  radarSettings.radarSweep = (d.radarSweep !== false);
  radarSettings.buzzerEnabled = (d.buzzerEnabled !== false);
  radarSettings.flightHistoryEnabled = (d.flightHistoryEnabled !== false);
  radarSettings.nightModeEnabled = !!d.nightModeEnabled;
  radarSettings.nightModeStart = d.nightModeStart || "22:00";
  radarSettings.nightModeEnd = d.nightModeEnd || "06:00";
  radarSettings.alarmEnabled = !!d.alarmEnabled;
  radarSettings.alarmTime = d.alarmTime || "07:00";
  radarSettings.clockOnly = !!d.clockOnly;
  radarSettings.radarOnly = !!d.radarOnly;
  applyFlightHistoryEnabled(radarSettings.flightHistoryEnabled);
}

async function saveFlightHistoryEnabled(enabled) {
  if (!radarSettings.loaded) {
    await loadRadarSettings();
  }
  radarSettings.flightHistoryEnabled = !!enabled;
  setStatus("Saving flight history setting...");
  try {
    const r = await fetch("/api/radar", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify(buildRadarPostBody())
    });
    if (!r.ok) throw new Error(`HTTP ${r.status}`);
    applyFlightHistoryEnabled(radarSettings.flightHistoryEnabled);
    setStatus(radarSettings.flightHistoryEnabled ? "Flight history enabled." : "Flight history disabled.", true);
  } catch (e) {
    setStatus(`Failed to save flight history setting: ${e.message}`, false);
  }
}

function escapeHtml(s) {
  return String(s).replace(/[&<>\"']/g, (c) =>
    ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;" }[c]));
}

function formatDuration(sec) {
  if (!sec || sec <= 0) return "-";
  const hours = Math.floor(sec / 3600);
  const mins = Math.floor((sec % 3600) / 60);
  const secs = sec % 60;
  if (hours > 0) return `${hours}h ${mins}m`;
  if (mins > 0) return `${mins}m ${secs}s`;
  return `${secs}s`;
}

function formatDeg(value) {
  const n = Number(value);
  if (!Number.isFinite(n) || n < 0) return "-";
  return `${Math.round(n)}°`;
}

function formatRangeKm(value) {
  const n = Number(value);
  if (!Number.isFinite(n) || n < 0) return "-";
  return `${n.toFixed(1)} km`;
}

function formatPathType(value) {
  const t = String(value || "").trim().toLowerCase();
  if (!t) return "-";
  if (t === "maneuvering") return "Maneuvering";
  if (t === "transit") return "Transit";
  if (t === "mixed") return "Mixed";
  return "Unknown";
}

function updateCallsignMeta(records) {
  const el = $("callsignMeta");
  if (!el) return;
  if (!state.callsign) {
    el.textContent = "";
    return;
  }
  const hexSet = new Set();
  const squawkSet = new Set();
  const daySet = new Set();
  for (const r of records) {
    const hex = String(r.hex || "").trim();
    const squawk = String(r.squawk || "").trim();
    if (hex) hexSet.add(hex);
    if (squawk) squawkSet.add(squawk);
    const firstSeen = Number(r.firstSeen || 0);
    if (firstSeen > 0) {
      daySet.add(new Date(firstSeen * 1000).toISOString().slice(0, 10));
    }
  }
  el.textContent = `Callsign ${state.callsign}: ${records.length} visible records, ${hexSet.size} hex, ${squawkSet.size} squawk, ${daySet.size} days in this page.`;
}

function isEmergencySquawk(squawk) {
  const code = String(squawk || "").trim();
  return code === "7500" || code === "7600" || code === "7700";
}

function renderRows(records) {
  const rows = $("rows");
  if (!rows) return;
  rows.innerHTML = records.map((r) => {
    const emergency = isEmergencySquawk(r.squawk);
    const callsign = String(r.callsign || "").trim();
    const callsignCell = callsign
      ? `<a href="?callsign=${encodeURIComponent(callsign)}" class="callsign-link" data-callsign="${escapeHtml(callsign)}">${escapeHtml(callsign)}</a>`
      : "-";
    return `
    <tr class="${emergency ? "emergency" : ""}">
      <td>${escapeHtml(r.firstSeenText || "-")}</td>
      <td>${escapeHtml(r.lastSeenText || "-")}</td>
      <td>${escapeHtml(r.hex || "-")}</td>
      <td>${callsignCell}</td>
      <td>${escapeHtml(r.squawk || "-")}</td>
      <td>${escapeHtml(r.dep || "-")}</td>
      <td>${escapeHtml(r.dest || "-")}</td>
      <td>${escapeHtml(r.location || "-")}</td>
      <td>${Math.round(Number(r.maxSpeedKts || 0))} kt</td>
      <td>${escapeHtml(String(r.maxAltFt ?? "-"))} ft</td>
      <td>${escapeHtml(String(r.sightings ?? 0))}</td>
      <td>${escapeHtml(formatDuration(r.durationSec || 0))}</td>
      <td>${escapeHtml(formatDeg(r.firstTrackDeg))}</td>
      <td>${escapeHtml(formatDeg(r.lastTrackDeg))}</td>
      <td>${escapeHtml(formatDeg(r.headingNetDeltaDeg))}</td>
      <td>${escapeHtml(formatDeg(r.headingTotalTurnDeg))}</td>
      <td>${escapeHtml(formatRangeKm(r.minRangeKm))}</td>
      <td>${escapeHtml(formatPathType(r.pathType))}</td>
    </tr>
  `;
  }).join("");
}

function updatePager(total, filtered) {
  const pageInfo = $("pageInfo");
  if (!pageInfo) return;
  const start = filtered === 0 ? 0 : state.offset + 1;
  const end = Math.min(state.offset + state.limit, filtered);
  pageInfo.textContent = filtered === 0
    ? "No records"
    : `Showing ${start}-${end} of ${filtered} / ${total}`;
  $("prev").disabled = state.offset === 0;
  $("next").disabled = end >= filtered;
}

async function loadHistory() {
  setStatus("Loading...");
  try {
    const params = new URLSearchParams({
      offset: String(state.offset),
      limit: String(state.limit),
      sort: state.sort,
      dir: state.dir,
      q: state.q,
      callsign: state.callsign,
      hex: state.hex,
      squawk: state.squawk,
    });
    const [historyResponse, radarResponse] = await Promise.all([
      fetch(`/api/history?${params.toString()}`),
      radarSettings.loaded ? Promise.resolve(null) : fetch("/api/radar")
    ]);
    if (!historyResponse.ok) throw new Error(`HTTP ${historyResponse.status}`);
    const d = await historyResponse.json();
    if (radarResponse) {
      if (!radarResponse.ok) throw new Error(`HTTP ${radarResponse.status}`);
      const radar = await radarResponse.json();
      radarSettings.loaded = true;
      radarSettings.lat = Number(radar.lat || 0);
      radarSettings.lon = Number(radar.lon || 0);
      radarSettings.locationName = radar.locationName || "";
      radarSettings.elevFt = Number(radar.elevFt || 0);
      radarSettings.rangeIndex = Number.isFinite(Number(radar.rangeIndex)) ? Number(radar.rangeIndex) : 0;
      radarSettings.useMiles = !!radar.useMiles;
      radarSettings.showRunways = !!radar.showRunways;
      radarSettings.showGround = !!radar.showGround;
      radarSettings.clockWindowSec = Number(radar.clockWindowSec || 0);
      radarSettings.clockSweep = (radar.clockSweep !== false);
      radarSettings.clockDigital = !!radar.clockDigital;
      radarSettings.clockFlip = !!radar.clockFlip;
      radarSettings.clock24Hour = (radar.clock24Hour !== false);
      radarSettings.tempUnit = radar.tempUnit || "F";
      radarSettings.radarSweep = (radar.radarSweep !== false);
      radarSettings.buzzerEnabled = (radar.buzzerEnabled !== false);
      radarSettings.flightHistoryEnabled = (radar.flightHistoryEnabled !== false);
      radarSettings.nightModeEnabled = !!radar.nightModeEnabled;
      radarSettings.nightModeStart = radar.nightModeStart || "22:00";
      radarSettings.nightModeEnd = radar.nightModeEnd || "06:00";
      radarSettings.alarmEnabled = !!radar.alarmEnabled;
      radarSettings.alarmTime = radar.alarmTime || "07:00";
      radarSettings.clockOnly = !!radar.clockOnly;
      radarSettings.radarOnly = !!radar.radarOnly;
      applyFlightHistoryEnabled(radarSettings.flightHistoryEnabled);
    }
    const records = Array.isArray(d.records) ? d.records : [];
    renderRows(records);
    updateCallsignMeta(records);
    updatePager(Number(d.total || 0), Number(d.filtered || 0));
    const used = Number(d.usedBytes || 0);
    const totalBytes = Number(d.totalBytes || 0);
    const fileCount = Number(d.fileCount || 0);
    const percent = totalBytes > 0 ? Math.round((used / totalBytes) * 100) : 0;
    $("meta").textContent = `${fileCount} files, ${used} / ${totalBytes} bytes used (${percent}%)`;
    setStatus(records.length === 0 ? "No matching records." : `Loaded ${records.length} records.`, true);
  } catch (e) {
    setStatus(`Failed to load history: ${e.message}`, false);
  }
}

let searchTimer = 0;
function scheduleReload(resetOffset) {
  if (resetOffset) {
    state.offset = 0;
  }
  if (searchTimer) {
    clearTimeout(searchTimer);
  }
  searchTimer = setTimeout(loadHistory, 250);
}

$("search").addEventListener("input", (e) => { state.q = e.target.value.trim(); scheduleReload(true); });
$("callsign").addEventListener("input", (e) => { state.callsign = e.target.value.trim(); syncUrlFromState(); scheduleReload(true); });
$("hex").addEventListener("input", (e) => { state.hex = e.target.value.trim(); scheduleReload(true); });
$("squawk").addEventListener("input", (e) => { state.squawk = e.target.value.trim(); scheduleReload(true); });
$("sort").addEventListener("change", (e) => { state.sort = e.target.value; scheduleReload(true); });
$("dir").addEventListener("change", (e) => { state.dir = e.target.value; scheduleReload(true); });
$("limit").addEventListener("change", (e) => { state.limit = Number(e.target.value || 50); scheduleReload(true); });
$("refresh").addEventListener("click", () => loadHistory());
$("prev").addEventListener("click", () => { state.offset = Math.max(0, state.offset - state.limit); loadHistory(); });
$("next").addEventListener("click", () => { state.offset += state.limit; loadHistory(); });
$("flightHistoryEnabled").addEventListener("change", (e) => saveFlightHistoryEnabled(e.target.checked));
$("clear").addEventListener("click", async () => {
  if (!confirm("Clear all saved flight history?")) return;
  setStatus("Clearing...");
  try {
    const r = await fetch("/api/history/clear", { method: "POST" });
    if (!r.ok) throw new Error(`HTTP ${r.status}`);
    state.offset = 0;
    await loadHistory();
  } catch (e) {
    setStatus(`Clear failed: ${e.message}`, false);
  }
});

$("rows").addEventListener("click", (e) => {
  const link = e.target.closest("a.callsign-link");
  if (!link) {
    return;
  }
  e.preventDefault();
  applyCallsignFilter(link.dataset.callsign || "");
});

initFiltersFromUrl();
loadHistory();