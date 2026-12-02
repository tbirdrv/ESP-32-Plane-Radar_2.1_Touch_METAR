"use strict";

const $ = (id) => document.getElementById(id);
const escapeHtml = (value) => String(value ?? "").replace(/[&<>"']/g, (c) =>
  ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;" }[c]));

function formatAge(seconds) {
  const value = Number(seconds);
  if (!Number.isFinite(value) || value <= 0) return "Not available";
  if (value < 60) return `${value}s ago`;
  return `${Math.floor(value / 60)}m ago`;
}

function renderHeatmap(hours) {
  const max = Math.max(1, ...hours);
  $("heatmap").innerHTML = hours.map((count, hour) => {
    const level = Math.ceil(count / max * 4);
    return `<div class="heat-cell level-${level}" title="${hour}:00: ${count} flights"><span>${hour}</span><b>${count}</b></div>`;
  }).join("");
}

async function load() {
  const response = await fetch("/api/briefing");
  if (!response.ok) throw new Error(`HTTP ${response.status}`);
  const data = await response.json();
  $("airport").textContent = `${data.airport || "Custom Location"} Briefing`;
  $("summary").innerHTML =
    `<div><span>Elevation</span><b>${data.elevationFt ?? "-"} ft</b></div>` +
    `<div><span>Temperature</span><b>${escapeHtml(data.temperature || "-")}</b></div>` +
    `<div><span>Weather age</span><b>${formatAge(data.weatherAgeSec)}</b></div>` +
    `<div><span>METAR age</span><b>${formatAge(data.metarAgeSec)}</b></div>` +
    `<div><span>Runways</span><b>${escapeHtml(data.runwayStatus || "not fetched")}</b></div>` +
    `<div><span>Tracked now</span><b>${data.currentAircraft ?? 0}</b></div>`;
  const existingMetar = document.querySelector(".metar");
  if (existingMetar) existingMetar.remove();
  $("summary").insertAdjacentHTML("afterend", `<pre class="metar"><b>Decoded METAR</b>\n${escapeHtml(data.metarDecoded || "Unavailable")}\n\n<b>Raw METAR</b>\n${escapeHtml(data.metar || "Unavailable")}</pre>`);

}

load().catch((error) => { $("status").textContent = `Could not load briefing: ${error.message}`; $("status").className = "status err"; });

$("refresh").addEventListener("click", async () => {
  $("status").textContent = "Refreshing weather...";
  try {
    const response = await fetch("/api/briefing/refresh", { method: "POST" });
    if (!response.ok) throw new Error(`HTTP ${response.status}`);
    await load();
    $("status").textContent = "Weather refreshed.";
    $("status").className = "status ok";
  } catch (error) {
    $("status").textContent = `Refresh failed: ${error.message}`;
    $("status").className = "status err";
  }
});
