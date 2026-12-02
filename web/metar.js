"use strict";

const $ = (id) => document.getElementById(id);
const statusEl = $("status");
const airportsEl = $("airports");
const metarHistoryEl = $("metar-history");
const metarHistoryStatusEl = $("metar-history-status");
const refreshButton = $("refresh");
const selected = new Set();
const airportInfo = new Map();
let nearby = [];
let refreshPollTimer = null;
let refreshMonitorStartedAt = 0;

function setStatus(message, ok) {
  statusEl.textContent = message || "";
  statusEl.className = "status" + (ok === false ? " err" : ok === true ? " ok" : "");
}

function escapeHtml(value) {
  return String(value ?? "").replace(/[&<>"']/g, (c) =>
    ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;" }[c]));
}

function updateSelectedCount() {
  $("selection-count").textContent = selected.size
    ? `${selected.size} of 20 airports selected.`
    : "0 of 20 airports selected. Save to clear the device's airport list.";
  $("clear-airports").disabled = selected.size === 0;
}

function renderAirports() {
  airportsEl.replaceChildren();
  const options = new Map(nearby.map((airport) => [airport.ident, airport]));
  for (const ident of selected) {
    if (!options.has(ident)) {
      options.set(ident, airportInfo.get(ident) || { ident, name: "" });
    }
  }
  for (const airport of options.values()) {
    const label = document.createElement("label");
    label.className = "chk metar-airport";
    const checkbox = document.createElement("input");
    checkbox.type = "checkbox";
    checkbox.value = airport.ident;
    checkbox.checked = selected.has(airport.ident);
    checkbox.disabled = !checkbox.checked && selected.size >= 20;
    checkbox.addEventListener("change", () => {
      if (checkbox.checked) selected.add(airport.ident);
      else selected.delete(airport.ident);
      renderAirports();
      updateSelectedCount();
    });
    const text = document.createElement("span");
    const distance = Number(airport.distanceKm);
    text.innerHTML = `<b>${escapeHtml(airport.ident)}</b> ${escapeHtml(airport.name || "")}` +
      ` <span class="muted">${Number.isFinite(distance) ? `${distance.toFixed(1)} km` : ""}</span>`;
    label.append(checkbox, text);
    airportsEl.append(label);
  }
  updateSelectedCount();
}

async function loadConfig() {
  const response = await fetch("/api/metar/config");
  if (!response.ok) throw new Error(`HTTP ${response.status}`);
  const config = await response.json();
  $("base").value = config.base || "";
  $("metar-dwell").value = config.metarDwellSec || 10;
  $("radar-dwell").value = config.radarDwellSec || 60;
  $("mode-mixed").checked = config.mode === "radarMetar";
  $("mode-metar").checked = config.mode !== "radarMetar";
  for (const value of config.selected || []) {
    const ident = String(value).toUpperCase();
    selected.add(ident);
    airportInfo.set(ident, { ident, name: "" });
  }
  updateSelectedCount();
  if (config.base) await searchNearby(false);
}

async function searchNearby(showStatus = true) {
  const base = $("base").value.trim().toUpperCase();
  if (!/^[A-Z0-9]{4}$/.test(base)) {
    throw new Error("Enter a four-character ICAO identifier.");
  }
  if (showStatus) setStatus(`Finding airports near ${base}...`);
  const response = await fetch(`/api/metar/nearby?airport=${encodeURIComponent(base)}`);
  if (!response.ok) {
    const result = await response.json().catch(() => ({}));
    throw new Error(result.error || `HTTP ${response.status}`);
  }
  const result = await response.json();
  nearby = Array.isArray(result.airports) ? result.airports : [];
  for (const airport of nearby) {
    airportInfo.set(airport.ident, airport);
  }
  renderAirports();
  if (showStatus) {
    setStatus(nearby.length
      ? `Found ${nearby.length} nearby METAR stations.`
      : "No nearby METAR stations were found.", nearby.length > 0);
  }
}

async function addAirport() {
  const ident = $("custom-airport").value.trim().toUpperCase();
  if (!/^[A-Z0-9]{4}$/.test(ident)) {
    throw new Error("Enter a four-character ICAO identifier.");
  }
  if (selected.has(ident)) {
    throw new Error(`${ident} is already selected.`);
  }
  if (selected.size >= 20) {
    throw new Error("You can select up to 20 airports.");
  }

  let airport = nearby.find((candidate) => candidate.ident === ident);
  if (!airport) {
    const response = await fetch(`/api/metar/airport?ident=${encodeURIComponent(ident)}`);
    if (!response.ok) {
      const result = await response.json().catch(() => ({}));
      throw new Error(result.error || `HTTP ${response.status}`);
    }
    const result = await response.json();
    airport = result.airport;
    if (!airport || airport.ident !== ident) {
      throw new Error("The station lookup returned no matching METAR airport.");
    }
  }
  airportInfo.set(ident, airport);
  selected.add(ident);
  $("custom-airport").value = "";
  renderAirports();
  setStatus(`Added ${ident}. ${selected.size} of 20 airports selected.`, true);
}

async function save(ev) {
  ev.preventDefault();
  const airports = Array.from(selected);
  if (airports.length > 20) {
    setStatus("Select no more than 20 airports.", false);
    return;
  }
  const body = {
    base: $("base").value.trim().toUpperCase(),
    airports,
    metarDwellSec: Number($("metar-dwell").value),
    radarDwellSec: Number($("radar-dwell").value),
    mode: $("mode-mixed").checked ? "radarMetar" : "metar"
  };
  setStatus("Saving...");
  try {
    const response = await fetch("/api/metar/config", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify(body)
    });
    if (!response.ok) {
      const result = await response.json().catch(() => ({}));
      throw new Error(result.error || `HTTP ${response.status}`);
    }
    setStatus(airports.length
      ? "Saved settings. METAR refresh requested."
      : "Saved settings; all selected METAR airports cleared.", true);
  } catch (error) {
    setStatus(`Save failed: ${error.message}`, false);
  }
}

function renderMetarHistory(reports) {
  metarHistoryEl.replaceChildren();
  const newestFirst = reports.slice().reverse();
  for (const report of newestFirst) {
    const entry = document.createElement("article");
    entry.className = "metar-history-entry";

    const header = document.createElement("div");
    header.className = "metar-history-header";
    const ident = document.createElement("strong");
    ident.textContent = report.ident || "Unknown airport";
    const received = document.createElement("time");
    const receivedAt = Number(report.receivedAt);
    if (Number.isFinite(receivedAt) && receivedAt > 0) {
      const date = new Date(receivedAt * 1000);
      received.dateTime = date.toISOString();
      received.textContent = `Received ${date.toLocaleString()}`;
    } else {
      const age = Number(report.receivedAgeSec);
      if (Number.isFinite(age) && age >= 0) {
        const estimatedDate = new Date(Date.now() - age * 1000);
        received.dateTime = estimatedDate.toISOString();
        received.textContent =
          `Received ${estimatedDate.toLocaleString()} (estimated)`;
      } else {
        received.textContent = "Received time unavailable";
      }
    }
    header.append(ident, received);

    const raw = document.createElement("pre");
    raw.textContent = report.raw || "METAR text unavailable";
    entry.append(header, raw);
    metarHistoryEl.append(entry);
  }
  metarHistoryStatusEl.textContent = newestFirst.length
    ? `${newestFirst.length} received report${newestFirst.length === 1 ? "" : "s"} in the last 15 minutes.`
    : "No METAR reports received in the last 15 minutes.";
}

async function loadMetarHistory() {
  const response = await fetch("/api/metar/history", { cache: "no-store" });
  if (!response.ok) throw new Error(`HTTP ${response.status}`);
  const result = await response.json();
  renderMetarHistory(Array.isArray(result.reports) ? result.reports : []);
}

async function pollRefreshStatus() {
  const response = await fetch("/api/metar/refresh/status", { cache: "no-store" });
  if (!response.ok) throw new Error(`HTTP ${response.status}`);
  const status = await response.json();
  if (status.pending) {
    const progress = `${status.completed}/${status.total} reports received`;
    const elapsedSeconds = Math.floor(
      (Date.now() - refreshMonitorStartedAt) / 1000);
    const elapsed = ` (${elapsedSeconds}s)`;
    setStatus(status.queued
      ? `Refresh queued; current fetch: ${progress}${elapsed}.`
      : `Refreshing METARs: ${progress}${elapsed}.`);
    return;
  }
  if (!status.finished) {
    setStatus("Waiting for the METAR refresh to start...");
    return;
  }

  if (refreshPollTimer !== null) {
    window.clearInterval(refreshPollTimer);
    refreshPollTimer = null;
  }
  refreshButton.disabled = false;
  const result = `${status.completed}/${status.total} reports received`;
  const elapsedSeconds = Math.floor(
    (Date.now() - refreshMonitorStartedAt) / 1000);
  setStatus(status.succeeded
    ? `Refresh finished in ${elapsedSeconds}s: ${result}.`
    : `Refresh finished with an error after ${elapsedSeconds}s: ${result}.`,
  status.succeeded);
}

$("find").addEventListener("click", async () => {
  try {
    await searchNearby();
  } catch (error) {
    setStatus(`Airport lookup failed: ${error.message}`, false);
  }
});

$("clear-airports").addEventListener("click", () => {
  selected.clear();
  renderAirports();
  setStatus("Cleared the selection. Save to apply it to the device.", true);
});

$("add-airport").addEventListener("click", async () => {
  setStatus("Looking up airport...");
  try {
    await addAirport();
  } catch (error) {
    setStatus(`Could not add airport: ${error.message}`, false);
  }
});

$("refresh").addEventListener("click", async () => {
  refreshButton.disabled = true;
  setStatus("Starting METAR refresh...");
  try {
    const response = await fetch("/api/metar/refresh", { method: "POST" });
    if (!response.ok) {
      const result = await response.json().catch(() => ({}));
      throw new Error(result.error || `HTTP ${response.status}`);
    }
    refreshMonitorStartedAt = Date.now();
    if (refreshPollTimer !== null) window.clearInterval(refreshPollTimer);
    refreshPollTimer = window.setInterval(() => {
      pollRefreshStatus().catch((error) =>
        setStatus(`Could not check refresh progress: ${error.message}`, false));
    }, 500);
    pollRefreshStatus().catch((error) =>
      setStatus(`Could not check refresh progress: ${error.message}`, false));
  } catch (error) {
    refreshButton.disabled = false;
    setStatus(`Refresh failed: ${error.message}`, false);
  }
});

$("metar-form").addEventListener("submit", save);
loadConfig().catch((error) => setStatus(`Could not load configuration: ${error.message}`, false));
loadMetarHistory().catch((error) => {
  metarHistoryStatusEl.textContent = `Could not load received reports: ${error.message}`;
});
window.setInterval(() => {
  loadMetarHistory().catch((error) => {
    metarHistoryStatusEl.textContent = `Could not load received reports: ${error.message}`;
  });
}, 15000);
