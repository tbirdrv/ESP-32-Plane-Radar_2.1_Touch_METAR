"use strict";

const $ = (id) => document.getElementById(id);
const listEl = $("list");
const statusEl = $("status");
let state = { max: 10, locations: [] };

function setStatus(msg, ok) {
  statusEl.textContent = msg || "";
  statusEl.className = "status" + (ok === false ? " err" : ok === true ? " ok" : "");
}

function escapeHtml(s) {
  return String(s).replace(/[&<>\"']/g, (c) =>
    ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;" }[c]));
}

async function readApiError(response, context) {
  let payload = null;
  try {
    payload = await response.json();
  } catch (_e) {
    // Fall through to HTTP-status wording below.
  }

  const error = payload && payload.error ? String(payload.error) : "";
  if (context && context.action === "save") {
    const airport = String(context.airport || "").trim().toUpperCase();
    if (error === "airport not found") {
      return `Airport ${airport || "identifier"} was not found. Try the 4-letter ICAO code if you know it, or check that the field is in the aviationweather.gov station database.`;
    }
    if (error === "invalid location") {
      return `Airport ${airport || "identifier"} was found, but the returned coordinates could not be saved. Try another saved-location slot.`;
    }
  }

  if (error === "invalid slot") {
    return "That saved-location slot is not available. Reload the page and try again.";
  }
  if (error === "bad json" || error === "bad action") {
    return "The device did not understand this request. Reload the page and try again.";
  }
  if (response.status === 400) {
    return error ? `The device rejected the request: ${error.replace(/_/g, " ")}.` : "The device rejected the request. Check the identifier and try again.";
  }
  if (response.status === 404) {
    return "The device could not find the location lookup service. Refresh the page and try again.";
  }
  if (response.status >= 500) {
    return "The device had an internal error while processing the location request. Try again after a few seconds.";
  }
  return `Request failed with HTTP ${response.status}.`;
}

async function load() {
  try {
    const r = await fetch("/api/locations");
    if (!r.ok) throw new Error(await readApiError(r));
    state = await r.json();
    render();
  } catch (e) {
    setStatus("Failed to load: " + e.message, false);
  }
}

function render() {
  listEl.innerHTML = "";
  const valid = state.locations.filter((l) => l.valid);
  const slotSelect = $("slot");
  const selectedSlot = Number(slotSelect.value);
  slotSelect.innerHTML = "";
  for (const location of state.locations) {
    const option = document.createElement("option");
    option.value = String(location.slot);
    option.textContent = location.valid
      ? `Slot ${location.slot + 1}: ${location.name || "Unnamed"} (replace)`
      : `Slot ${location.slot + 1}: Empty`;
    slotSelect.append(option);
  }
  const free = state.locations.find((location) => !location.valid);
  slotSelect.value = String(free ? free.slot :
    (Number.isInteger(selectedSlot) && selectedSlot >= 0 && selectedSlot < state.max ? selectedSlot : 0));
  if (!valid.length) {
    listEl.innerHTML = '<p class="muted">No saved locations yet.</p>';
  }
  for (const loc of valid) {
    const div = document.createElement("div");
    div.className = "loc" + (loc.active ? " active" : "");
    const icao = String(loc.name || "").trim().toUpperCase();
    const lat = Number(loc.lat);
    const lon = Number(loc.lon);
    const coord = `${lat.toFixed(6)},${lon.toFixed(6)}`;
    const liveAtc = /^[A-Z0-9]{4}$/.test(icao)
      ? ` · <a href="https://www.liveatc.net/search/?icao=${encodeURIComponent(icao)}" target="_blank" rel="noopener">LiveATC</a>`
      : "";
    const mapLinks = ` · <a href="https://www.google.com/maps/search/?api=1&query=${encodeURIComponent(coord)}" target="_blank" rel="noopener">Google Map</a>` +
      ` · <a href="https://skyvector.com/?ll=${encodeURIComponent(coord)}&chart=301&zoom=2" target="_blank" rel="noopener">SkyVector</a>`;
    const runwayStatus = loc.runwayStatus === "ready" ? "✓ Ready" :
                         (loc.runwayStatus || "not_fetched").replace(/_/g, " ");
    const runwayDetail = loc.runwayError ? ` (${escapeHtml(loc.runwayError)})` : "";
    div.innerHTML =
      `<div class="loc-h"><b>${escapeHtml(loc.name || "(unnamed)")}</b>${loc.active ? " ●" : ""}</div>` +
      `<div class="muted">${lat.toFixed(6)}, ${lon.toFixed(6)} · ${Number(loc.elevFt || 0)} ft · Runways: ${escapeHtml(runwayStatus)}${runwayDetail}${liveAtc}${mapLinks}</div>`;

    const actions = document.createElement("div");
    actions.className = "loc-actions";

    const useBtn = document.createElement("button");
    useBtn.textContent = "Use";
    useBtn.disabled = loc.active;
    useBtn.onclick = () => act({ action: "use", slot: loc.slot });

    const delBtn = document.createElement("button");
    delBtn.textContent = "Delete";
    delBtn.className = "danger";
    delBtn.onclick = () => act({ action: "delete", slot: loc.slot });

    const refreshBtn = document.createElement("button");
    refreshBtn.textContent = "Refresh runways";
    refreshBtn.onclick = () => act({ action: "refresh_runways", slot: loc.slot });

    actions.append(useBtn, refreshBtn, delBtn);
    div.append(actions);
    listEl.append(div);
  }

}

async function act(payload) {
  setStatus("Working…");
  try {
    const r = await fetch("/api/locations", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify(payload),
    });
    if (!r.ok) throw new Error(await readApiError(r, payload));
    setStatus("", true);
    await load();
  } catch (e) {
    setStatus("Failed: " + e.message, false);
  }
}

$("add-form").addEventListener("submit", (ev) => {
  ev.preventDefault();
  act({
    action: "save",
    slot: Number($("slot").value),
    airport: $("airport").value.trim(),
  }).then(() => {
    $("airport").value = "";
  });
});

load();
