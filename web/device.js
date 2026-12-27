"use strict";

const $ = (id) => document.getElementById(id);
const statusEl = $("status");
const kmPerMile = 1.609344;
const rangePresetsKm = [1.609344, 8.04672, 16.09344, 24.14016, 32.18688, 40.2336];

function setStatus(msg, ok) {
  statusEl.textContent = msg || "";
  statusEl.className = "status" + (ok === false ? " err" : ok === true ? " ok" : "");
}

function setOtaStatus(msg, ok) {
  const el = $("ota-status");
  if (!el) return;
  el.textContent = msg || "";
  el.style.color = ok === true ? "var(--ok)" : ok === false ? "var(--err)" : "";
}

function setFsStatus(msg, ok) {
  const el = $("fs-status");
  if (!el) return;
  el.textContent = msg || "";
  el.style.color = ok === true ? "var(--ok)" : ok === false ? "var(--err)" : "";
}

function setAirlabsStatus(msg, ok) {
  const el = $("airlabs-status");
  if (!el) return;
  el.textContent = msg || "";
  el.style.color = ok === true ? "var(--ok)" : ok === false ? "var(--err)" : "";
}

let otaLatestInfo = null;
let otaAutoRebootTimer = null;

function startOtaAutoRebootCountdown(seconds, reasonLabel) {
  if (otaAutoRebootTimer) {
    clearInterval(otaAutoRebootTimer);
    otaAutoRebootTimer = null;
  }

  let remaining = Math.max(1, Number(seconds) || 5);
  setOtaStatus((reasonLabel || "OTA complete") + `. Auto reboot in ${remaining}s...`, true);
  setStatus(`Device will auto reboot in ${remaining}s.`, true);

  otaAutoRebootTimer = setInterval(async () => {
    remaining -= 1;
    if (remaining > 0) {
      setOtaStatus((reasonLabel || "OTA complete") + `. Auto reboot in ${remaining}s...`, true);
      setStatus(`Device will auto reboot in ${remaining}s.`, true);
      return;
    }

    clearInterval(otaAutoRebootTimer);
    otaAutoRebootTimer = null;
    setOtaStatus("Rebooting device now...", true);
    setStatus("Rebooting device now...", true);
    try {
      await fetch("/api/restart", { method: "POST" });
    } catch (_e) {
      // Expected: network drops as the device restarts.
    }
    setStatus("Device is restarting — reconnect in a few seconds.", true);
  }, 1000);
}

async function uploadFirmwareOverOta(file, expectedSha256) {
  return new Promise((resolve, reject) => {
    const xhr = new XMLHttpRequest();
    const progressEl = $("ota-progress");

    const shaParam = expectedSha256 ? ("?sha256=" + encodeURIComponent(expectedSha256)) : "";
    xhr.open("POST", "/api/ota/upload" + shaParam, true);

    xhr.responseType = "json";

    xhr.upload.onprogress = (event) => {
      if (!progressEl) return;
      if (!event.lengthComputable) return;
      progressEl.hidden = false;
      const pct = Math.min(100, Math.max(0, Math.round((event.loaded / event.total) * 100)));
      progressEl.value = pct;
      setOtaStatus("Uploading firmware... " + pct + "%", undefined);
    };

    xhr.onload = () => {
      let payload = xhr.response;
      if (!payload || typeof payload !== "object") {
        try {
          payload = JSON.parse(xhr.responseText || "{}");
        } catch (_e) {
          payload = {};
        }
      }
      if (xhr.status >= 200 && xhr.status < 300 && payload.ok) {
        resolve(payload);
      } else {
        const message = payload.error || payload.message || ("HTTP " + xhr.status);
        reject(new Error(message));
      }
    };

    xhr.onerror = () => reject(new Error("Network error during OTA upload"));

    const form = new FormData();
    form.append("firmware", file, file.name);
    xhr.send(form);
  });
}

async function uploadFilesystemOverOta(file) {
  return new Promise((resolve, reject) => {
    const xhr = new XMLHttpRequest();
    const progressEl = $("fs-progress");

    xhr.open("POST", "/api/ota/uploadfs", true);
    xhr.responseType = "json";

    xhr.upload.onprogress = (event) => {
      if (!progressEl) return;
      if (!event.lengthComputable) return;
      progressEl.hidden = false;
      const pct = Math.min(100, Math.max(0, Math.round((event.loaded / event.total) * 100)));
      progressEl.value = pct;
      setFsStatus("Uploading filesystem... " + pct + "%", undefined);
    };

    xhr.onload = () => {
      let payload = xhr.response;
      if (!payload || typeof payload !== "object") {
        try {
          payload = JSON.parse(xhr.responseText || "{}");
        } catch (_e) {
          payload = {};
        }
      }
      if (xhr.status >= 200 && xhr.status < 300 && payload.ok) {
        resolve(payload);
      } else {
        const message = payload.error || payload.message || ("HTTP " + xhr.status);
        reject(new Error(message));
      }
    };

    xhr.onerror = () => reject(new Error("Network error during filesystem upload"));

    const form = new FormData();
    form.append("filesystem", file, file.name);
    xhr.send(form);
  });
}

function setOtaLatestUi(info, errorText) {
  const currentEl = $("ota-current-version");
  const latestEl = $("ota-latest-version");
  const assetEl = $("ota-latest-asset");
  const filesystemEl = $("ota-latest-filesystem");
  const installBtn = $("ota-install-latest");
  const prompt = $("ota-update-prompt");
  const promptVersion = $("ota-prompt-version");
  if (currentEl) currentEl.textContent = (info && info.currentVersion) || "--";

  if (errorText) {
    if (latestEl) latestEl.textContent = "unavailable";
    if (assetEl) assetEl.textContent = errorText;
    if (filesystemEl) filesystemEl.textContent = "--";
    if (installBtn) installBtn.disabled = true;
    if (prompt) prompt.hidden = true;
    return;
  }

  if (latestEl) {
    latestEl.textContent = (info && info.latestVersion) || "--";
    if (info && info.updateAvailable) {
      latestEl.textContent += " (update available)";
    }
  }
  if (assetEl) {
    assetEl.textContent = (info && info.assetName)
      ? `${info.assetName}${info.sha256Available ? " (sha256)" : ""}`
      : "No OTA app asset found";
  }
  if (filesystemEl) {
    filesystemEl.textContent = (info && info.filesystemAssetName)
      ? `${info.filesystemAssetName}${info.filesystemSha256Available ? " (sha256)" : ""}`
      : "No matching LittleFS image";
  }
  const promptVisible = !!(
    info &&
    info.updateAvailable &&
    info.installSupported &&
    !info.skipped
  );
  if (prompt) prompt.hidden = !promptVisible;
  if (promptVersion) {
    promptVersion.textContent = (info && info.latestVersion) || "";
  }
  if (installBtn) {
    installBtn.disabled = !(info && info.installSupported && info.updateAvailable);
  }
}

async function loadOtaLatestInfo() {
  try {
    const r = await fetch("/api/ota/latest");
    const info = await r.json();
    otaLatestInfo = info;
    if (!r.ok || !info.ok) {
      throw new Error(info.error || ("HTTP " + r.status));
    }
    setOtaLatestUi(info, "");
    if (!info.installSupported) {
      setOtaStatus(
        "Latest release must include both firmware and LittleFS images before it can be installed.",
        false
      );
    } else if (info.updateAvailable) {
      setOtaStatus(
        info.skipped
          ? "Skipped " + info.latestVersion + "; you'll be prompted for a newer release."
          : "Firmware + LittleFS update available: " + info.latestVersion,
        true
      );
    } else {
      setOtaStatus("Firmware is up to date.", true);
    }
  } catch (e) {
    otaLatestInfo = null;
    setOtaLatestUi({ currentVersion: $("ota-current-version") && $("ota-current-version").textContent }, e.message);
    setOtaStatus("Failed to check latest release: " + e.message, false);
  }
}

async function computeFileSha256Hex(file) {
  if (!window.crypto || !window.crypto.subtle) {
    throw new Error("Browser does not support WebCrypto SHA-256");
  }
  const buf = await file.arrayBuffer();
  const digest = await window.crypto.subtle.digest("SHA-256", buf);
  const bytes = new Uint8Array(digest);
  let hex = "";
  for (const b of bytes) {
    hex += b.toString(16).padStart(2, "0");
  }
  return hex;
}

async function installLatestOta() {
  if (!otaLatestInfo || !otaLatestInfo.installSupported) {
    setOtaStatus(
      "The latest release needs both firmware and LittleFS images before it can be installed.",
      false
    );
    return;
  }

  const verify = !!($("ota-verify-latest") && $("ota-verify-latest").checked);
  setOtaStatus("Installing firmware and required LittleFS files from GitHub...", undefined);

  const r = await fetch("/api/ota/latest/install", {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify({ verifySha256: verify })
  });
  const payload = await r.json();
  if (!r.ok || !payload.ok) {
    throw new Error(payload.error || ("HTTP " + r.status));
  }

  const firmwareKb =
    Math.round((Number(payload.firmwareBytes || 0) / 1024) * 10) / 10;
  const filesystemKb =
    Math.round((Number(payload.filesystemBytes || 0) / 1024) * 10) / 10;
  setOtaStatus(
    "Firmware (" + firmwareKb + " KB) and LittleFS (" + filesystemKb +
      " KB) installed. Restarting is required.",
    true
  );
  setStatus("Firmware and required LittleFS update installed.", true);
  startOtaAutoRebootCountdown(5, "Firmware + LittleFS install complete");
}

async function skipLatestOta() {
  if (!otaLatestInfo || !otaLatestInfo.latestVersion) return;
  const r = await fetch("/api/ota/latest/skip", {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify({ version: otaLatestInfo.latestVersion })
  });
  const payload = await r.json();
  if (!r.ok || !payload.ok) {
    throw new Error(payload.error || ("HTTP " + r.status));
  }
  await loadOtaLatestInfo();
}

async function loadAdsbSettings() {
  try {
    const r = await fetch("/api/adsb/settings");
    const payload = await r.json();
    if (!r.ok || !payload.ok) {
      throw new Error(payload.error || ("HTTP " + r.status));
    }
    const hasKey = !!payload.hasAirlabsKey;
    const masked = payload.airlabsKeyMasked || "";
    setAirlabsStatus(
      hasKey ? ("AirLabs key saved on this device: " + masked) : "No AirLabs key saved on this device.",
      hasKey ? true : undefined
    );
  } catch (e) {
    setAirlabsStatus("Failed to load AirLabs key status: " + e.message, false);
  }
}

function escapeHtml(s) {
  return String(s).replace(/[&<>\"']/g, (c) =>
    ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;" }[c]));
}

function formatAgoMs(ms) {
  const value = Number(ms || 0);
  if (!Number.isFinite(value) || value <= 0) return "never";
  const sec = Math.floor(value / 1000);
  if (sec < 60) return sec + "s ago";
  const min = Math.floor(sec / 60);
  if (min < 60) return min + "m ago";
  const hr = Math.floor(min / 60);
  return hr + "h " + (min % 60) + "m ago";
}

function formatSinceBootTimestampAgo(lastTimestampMs, uptimeSec) {
  const last = Number(lastTimestampMs || 0);
  const uptimeMs = Number(uptimeSec || 0) * 1000;
  if (!Number.isFinite(last) || last <= 0 || !Number.isFinite(uptimeMs) || uptimeMs <= 0) {
    return "never";
  }
  if (last > uptimeMs) {
    return "just now";
  }
  return formatAgoMs(uptimeMs - last);
}

function formatTimestamp(seconds) {
  const value = Number(seconds || 0);
  if (!Number.isFinite(value) || value <= 0) return "time not synced";
  return new Date(value * 1000).toLocaleString();
}

function renderDuration(seconds) {
  const value = Number(seconds || 0);
  if (!Number.isFinite(value) || value <= 0) return "unknown";
  return formatUptime(Math.round(value));
}

function renderRebootLog(entries) {
  const host = $("reboot-log");
  if (!host) return;
  if (!Array.isArray(entries) || entries.length === 0) {
    host.innerHTML = `<p class="muted">No reboot history has been recorded yet.</p>`;
    return;
  }

  const rows = entries.slice().reverse().map((entry) => {
    const planned = entry.planned ? `, planned: ${escapeHtml(entry.planned_reason || "yes")}` : "";
    const previousUptime = renderDuration(entry.previous_uptime_sec);
    const reason = escapeHtml(entry.reason || "unknown");
    const firmware = escapeHtml(entry.previous_running_version || entry.version || "unknown");
    const health = entry.previous_health || {};
    const healthLine = Object.keys(health).length > 0
      ? `<br>Health sample at ${renderDuration(health.sample_uptime_sec)}; ` +
        `internal heap ${health.internal_free_heap || 0} free / ` +
        `${health.internal_min_free_heap || 0} min, largest block ` +
        `${health.internal_largest_block || 0}; Wi-Fi ${health.wifi_status} / ` +
        `${health.wifi_rssi} dBm; ` +
        `stack headroom loop/ADS-B/runway/METAR/METAR-fetch ` +
        `${health.loop_stack_hwm_bytes || 0}/${health.adsb_stack_hwm_bytes || 0}/` +
        `${health.runway_stack_hwm_bytes || 0}/${health.metar_stack_hwm_bytes || 0}/` +
        `${health.metar_fetch_stack_hwm_bytes || 0} bytes`
      : "";
    const panic = entry.panic_dump;
    const panicLine = panic
      ? `<br>Panic task: ${escapeHtml(panic.task || "unknown")}, PC ` +
        `${escapeHtml(panic.pc || "unknown")}; backtrace: ` +
        `${(panic.backtrace || []).map((address) => escapeHtml(address)).join(" ")}; ` +
        `ELF SHA: ${escapeHtml(panic.elf_sha256 || "unknown")}`
      : "";
    return `<dt>#${entry.seq || "?"} ${reason}</dt>` +
      `<dd>${formatTimestamp(entry.time)}<br>` +
      `Firmware before reset: ${firmware}<br>` +
      `Previous run: ${previousUptime}${planned}<br>` +
      `Last phase: ${escapeHtml(entry.previous_phase || "unknown")}` +
      (entry.previous_phase_uptime_sec ? ` at ${renderDuration(entry.previous_phase_uptime_sec)}` : "") + `<br>` +
      `Heap at boot: ${entry.free_heap || 0} bytes free, min ${entry.min_free_heap || 0}` +
      `${healthLine}${panicLine}</dd>`;
  }).join("");

  host.innerHTML = `<dl class="reboot-log-entries">${rows}</dl>` +
    `<div class="reboot-log-actions">` +
    `<span class="reboot-log-action">` +
    `<a class="reboot-log-button" href="/api/reboot-log" target="_blank" rel="noopener noreferrer" aria-describedby="reboot-help-json">Raw reboot log JSON</a>` +
    `<span class="reboot-log-tooltip" id="reboot-help-json" role="tooltip">Opens the complete reboot history as JSON for copying or detailed analysis.</span>` +
    `</span>` +
    `<span class="reboot-log-action">` +
    `<a class="reboot-log-button" href="/api/core-dump/status" target="_blank" rel="noopener noreferrer" aria-describedby="reboot-help-status">Core dump status</a>` +
    `<span class="reboot-log-tooltip" id="reboot-help-status" role="tooltip">Shows whether a crash dump is available, its size, and panic details when readable. Some reset types do not create a dump.</span>` +
    `</span>` +
    `</div>`;
}

function formatRangeLabel(rangeIndex, useMiles) {
  const idx = Number(rangeIndex);
  const km = rangePresetsKm[idx] || rangePresetsKm[1];
  if (useMiles) {
    return (km / kmPerMile).toFixed(0) + " mi ring";
  }
  return km.toFixed(km >= 10 ? 0 : 1) + " km ring";
}

function troubleshootSummary(stats) {
  const adsb = stats.adsb || {};
  const activeFailures = adsb.consecutive_fetch_failures || 0;
  const emptyStreak = adsb.consecutive_empty_responses || 0;
  const tracked = adsb.currently_tracked || 0;

  if (adsb.aircraft_snapshot_stale) {
    return {
      tone: "warn",
      title: "Aircraft data is stale.",
      detail: `The last usable response was ${adsb.aircraft_snapshot_age_sec} seconds ago. Displayed aircraft positions may have changed.`
    };
  }

  if (activeFailures >= 2 && (adsb.last_aircraft_count || 0) === 0) {
    return {
      tone: "bad",
      title: "The request path is failing after connect.",
      detail: `The device reached the server, but the latest ${activeFailures} fetch(es) failed to produce usable aircraft data. Last code: ${adsb.last_http_code || 0}.`
    };
  }

  if ((adsb.successful_responses || 0) > 0 && tracked === 0 && emptyStreak >= 3) {
    return {
      tone: "warn",
      title: "The source is answering, but returning zero aircraft to this device.",
      detail: `HTTP 200 only means the web request succeeded. It does not mean aircraft were returned. This device has ${emptyStreak} consecutive successful empty replies.`
    };
  }

  if ((adsb.successful_responses || 0) === 0) {
    return {
      tone: "muted",
      title: "The device has not completed an ADS-B response yet.",
      detail: "Wait for a few polling cycles, then check whether requests, empty replies, or errors start increasing."
    };
  }

  return {
    tone: "ok",
    title: "The ADS-B pipeline looks healthy.",
    detail: `The device is receiving aircraft data. Last tracked count: ${tracked}.`
  };
}

function renderAdsbTroubleshooting(stats, radar) {
  const host = $("adsb-troubleshooting");
  if (!host) return;

  const adsb = stats.adsb || {};
  const summary = troubleshootSummary(stats);
  const useMiles = !!(radar && radar.useMiles);
  const rangeLabel = formatRangeLabel(radar && radar.rangeIndex, useMiles);
  const locationName = radar && radar.locationName ? radar.locationName : "Current radar location";
  const lat = radar && Number.isFinite(Number(radar.lat)) ? Number(radar.lat).toFixed(6) : "-";
  const lon = radar && Number.isFinite(Number(radar.lon)) ? Number(radar.lon).toFixed(6) : "-";
  const elev = radar && Number.isFinite(Number(radar.elevFt)) ? Number(radar.elevFt) + " ft" : "-";
  const lastMessage = adsb.last_status_message ? escapeHtml(adsb.last_status_message) : "No status message";

  host.innerHTML =
    `<div class="troubleshooting-summary ${summary.tone}">` +
      `<strong>${escapeHtml(summary.title)}</strong>` +
      `<p>${escapeHtml(summary.detail)}</p>` +
    `</div>` +
    `<dl class="troubleshooting-grid">` +
      `<dt>Configured Location</dt><dd>${escapeHtml(locationName)}<br>${lat}, ${lon} at ${elev}</dd>` +
      `<dt>Configured Range</dt><dd>${escapeHtml(rangeLabel)}${useMiles ? "" : ""}</dd>` +
      `<dt>Ground Targets</dt><dd>${radar && radar.showGround ? "Shown" : "Hidden"}</dd>` +
      `<dt>Last Source Status</dt><dd>${lastMessage}</dd>` +
      `<dt>Last HTTP Code</dt><dd>${adsb.last_http_code || 0}</dd>` +
      `<dt>Last Aircraft Count</dt><dd>${adsb.last_aircraft_count || 0}</dd>` +
      `<dt>Unique Aircraft Seen Since Boot</dt><dd>${adsb.total_aircraft_tracked_since_boot || 0}</dd>` +
      `<dt>Currently Tracked</dt><dd>${adsb.currently_tracked || 0}</dd>` +
      `<dt>Last Usable Aircraft Data</dt><dd>${adsb.has_aircraft_snapshot ? `${adsb.aircraft_snapshot_age_sec}s ago${adsb.aircraft_snapshot_stale ? " (stale)" : ""}` : "never"}</dd>` +
      `<dt>Empty Replies</dt><dd>${adsb.successful_empty_responses || 0} total / ${adsb.consecutive_empty_responses || 0} in a row</dd>` +
      `<dt>Active Failure Streak</dt><dd>${adsb.consecutive_fetch_failures || 0}</dd>` +
      `<dt>Last Non-Empty Reply</dt><dd>${formatSinceBootTimestampAgo(adsb.last_nonempty_response_ms, stats.uptime_sec)}</dd>` +
      `<dt>Why HTTP 200?</dt><dd>HTTP 200 only means the server successfully answered the request. The response body can still be a valid empty result such as <code>{"ac":[]}</code>.</dd>` +
    `</dl>` +
    `<p class="muted">If requests are successful but empty, the most likely causes are wrong radar coordinates, an unexpectedly small active range, upstream coverage gaps for that location, or a source-side change that now returns valid empty results for this client.</p>`;
}

async function loadInfo() {
  try {
    const r = await fetch("/api/device");
    if (!r.ok) throw new Error("HTTP " + r.status);
    const d = await r.json();
    const firmwareVersion = escapeHtml(d.version || "-");
    const repoDate = escapeHtml(d.repo_version_date || "-");
    const otaCurrent = $("ota-current-version");
    if (otaCurrent) {
      otaCurrent.textContent = d.version || "-";
    }
    $("info").innerHTML =
      `<dt>Firmware</dt><dd>${firmwareVersion} | Repo Date: ${repoDate}<br>` +
      `<a class="repo-url" href="https://github.com/tbirdrv/ESP-32-Plane-Radar_2.1_Touch_METAR" target="_blank" rel="noopener noreferrer">github.com/tbirdrv/ESP-32-Plane-Radar_2.1_Touch_METAR</a><br>` +
      `<span class="muted">This version of Plane-Radar was improved by Tony (TbirdRV) Kirk with the help of PIO.</span></dd>` +
      `<dt>Hostname</dt><dd>${escapeHtml(d.hostname || "-")}</dd>` +
      `<dt>mDNS</dt><dd>${escapeHtml(d.mdns || "-")}</dd>` +
      `<dt>IP address</dt><dd>${escapeHtml(d.ip || "-")}</dd>` +
      `<dt>Network</dt><dd>${escapeHtml(d.ssid || "-")}</dd>` +
      `<dt>Chip</dt><dd>${escapeHtml(d.chip || "-")}</dd>` +
      `<dt>Cores</dt><dd>${d.cores || "-"}</dd>` +
      `<dt>MAC Address</dt><dd>${escapeHtml(d.mac || "-")}</dd>` +
      `<dt>Reboot Count</dt><dd>${d.reboot_count || 0}</dd>` +
      `<dt>Last Reset</dt><dd>${escapeHtml(d.last_reset_reason || "unknown")}${d.last_reset_time ? " at " + new Date(d.last_reset_time * 1000).toLocaleString() : ""}</dd>` +
      `<dt>CPU Freq</dt><dd id="cpu-freq">-</dd>` +
      `<dt>Uptime</dt><dd id="uptime">-</dd>` +
      `<dt>Memory</dt><dd id="memory">-</dd>` +
      `<dt>WiFi Signal</dt><dd id="wifi-signal">-</dd>` +
      `<dt>WiFi Channel</dt><dd id="wifi-channel">-</dd>`;
    renderRebootLog(d.reboot_log);
    
    // Start loading real-time stats
    loadRealtimeStats();
    loadOtaLatestInfo();
    loadAdsbSettings();
  } catch (e) {
    setStatus("Failed to load device info: " + e.message, false);
  }
}

function formatUptime(sec) {
  if (sec < 60) return sec + "s";
  if (sec < 3600) return Math.floor(sec / 60) + "m " + (sec % 60) + "s";
  const h = Math.floor(sec / 3600);
  const m = Math.floor((sec % 3600) / 60);
  return h + "h " + m + "m";
}

function makeSparkPoints(values, width, height) {
  if (!Array.isArray(values) || values.length === 0) return "";
  if (values.length === 1) {
    const y = Math.round(height - (Math.max(0, Math.min(100, values[0])) / 100) * height);
    return `0,${y} ${width},${y}`;
  }

  const last = values.length - 1;
  let points = "";
  for (let i = 0; i < values.length; i++) {
    const x = Math.round((i / last) * width);
    const clamped = Math.max(0, Math.min(100, values[i] || 0));
    const y = Math.round(height - (clamped / 100) * height);
    points += `${x},${y}`;
    if (i !== last) points += " ";
  }
  return points;
}

function renderCpuGraph(stats) {
  const history = stats.cpu_history || {};
  const total = Array.isArray(history.total) ? history.total : [];
  const core0 = Array.isArray(history.core0) ? history.core0 : [];
  const core1 = Array.isArray(history.core1) ? history.core1 : [];

  const width = 300;
  const height = 100;
  const totalLine = $("cpu-total-line");
  const core0Line = $("cpu-core0-line");
  const core1Line = $("cpu-core1-line");
  if (totalLine) totalLine.setAttribute("points", makeSparkPoints(total, width, height));
  if (core0Line) core0Line.setAttribute("points", makeSparkPoints(core0, width, height));
  if (core1Line) core1Line.setAttribute("points", makeSparkPoints(core1, width, height));

  if ($("cpu-total-now")) $("cpu-total-now").textContent = (stats.cpu_load_total_percent || 0) + "%";
  if ($("cpu-core0-now")) $("cpu-core0-now").textContent = "Core 0: " + (stats.cpu_load_core0_percent || 0) + "%";
  if ($("cpu-core1-now")) $("cpu-core1-now").textContent = "Core 1: " + (stats.cpu_load_core1_percent || 0) + "%";
}

async function loadRealtimeStats() {
  try {
    const [statsResp, radarResp] = await Promise.all([
      fetch("/api/system/stats"),
      fetch("/api/radar")
    ]);
    if (!statsResp.ok) throw new Error("HTTP " + statsResp.status);
    if (!radarResp.ok) throw new Error("HTTP " + radarResp.status);
    const s = await statsResp.json();
    const radar = await radarResp.json();
    
    if ($("cpu-freq")) $("cpu-freq").textContent = s.cpu_freq_mhz + " MHz";
    if ($("uptime")) $("uptime").textContent = formatUptime(s.uptime_sec);
    if ($("memory")) {
      // Show free heap and minimum free heap
      const free_kb = s.free_heap_kb || 0;
      const min_free_kb = s.min_free_heap_kb || 0;
      $("memory").textContent = `Free: ${free_kb} KB (Min: ${min_free_kb} KB)`;
    }
    if ($("wifi-signal")) {
      const quality = s.wifi_quality_percent || 0;
      const bars = Math.round(quality / 20);
      const rssi_str = s.wifi_rssi + " dBm";
      $("wifi-signal").textContent = "▁▂▃▄▅".slice(5 - bars) + " " + rssi_str + " (" + quality + "%)";
    }
    if ($("wifi-channel")) $("wifi-channel").textContent = "CH " + s.wifi_channel;
    renderAdsbTroubleshooting(s, radar);
    
    // Also load detailed geek stats
    loadDetailedStats();
    
    // Refresh every 2 seconds
    setTimeout(loadRealtimeStats, 2000);
  } catch (e) {
    // Silently fail and retry, don't spam user
    setTimeout(loadRealtimeStats, 2000);
  }
}

async function loadDetailedStats() {
  try {
    const r = await fetch("/api/system/detailed-stats");
    if (!r.ok) throw new Error("HTTP " + r.status);
    const s = await r.json();
    
    if ($("detailed-stats")) {
      const adsb = s.adsb || {};
      const sensors = s.sensors || {};
      renderCpuGraph(s);
      
      let html = `<div class="stat-group"><strong>System Health</strong></div>` +
        `<dl>` +
        `<dt>Memory Heap</dt><dd>Free: ${s.free_heap_kb}KB / Max: ${s.max_free_heap_kb || 320}KB</dd>` +
        `<dt>RTOS Tasks</dt><dd>${s.rtos_tasks} running</dd>` +
        `<dt>Last Reset</dt><dd>${s.reset_reason || "-"}</dd>` +
        `</dl>` +
        `<div class="stat-group"><strong>Sensors</strong></div>` +
        `<dl>` +
        `<dt>Temperature</dt><dd>${sensors.temp_c || "?"}°C / ${sensors.temp_f || "?"}°F</dd>` +
        `<dt>Battery</dt><dd>${sensors.battery_v || "?"}V</dd>` +
        `<dt>Pitch/Roll</dt><dd>${sensors.accel_pitch_deg || 0}° / ${sensors.accel_roll_deg || 0}°</dd>` +
        `</dl>` +
        `<div class="stat-group"><strong>ADS-B Data</strong></div>` +
        `<dl>` +
        `<dt>Total Requests</dt><dd>${adsb.total_requests || 0}</dd>` +
        `<dt>HTTP 200 Responses</dt><dd>${adsb.successful_responses || 0} (${adsb.success_rate_percent || 0}%)</dd>` +
        `<dt>Errors</dt><dd>${adsb.http_errors || 0} HTTP, ${adsb.protocol_errors || 0} protocol, ${adsb.json_errors || 0} JSON</dd>` +
        `<dt>Unique Aircraft Seen</dt><dd>${adsb.total_aircraft_tracked_since_boot || 0} since boot / ${adsb.currently_tracked || 0} current</dd>` +
        `<dt>Empty Replies</dt><dd>${adsb.successful_empty_responses || 0} total / ${adsb.consecutive_empty_responses || 0} consecutive</dd>` +
        `<dt>Last Reply</dt><dd>${adsb.last_aircraft_count || 0} aircraft, HTTP ${adsb.last_http_code || 0}, status ${escapeHtml(adsb.last_status_message || "-")}</dd>` +
        `<dt>Data Volume</dt><dd>${adsb.payload_bytes_total || 0} KB total, ${adsb.payload_bytes_per_hr || 0} KB/hr</dd>` +
        `</dl>`;
      
      $("detailed-stats").innerHTML = html;
    }
  } catch (e) {
    // Silently fail
  }
}

async function loadAircraftList() {
  const select = $("test-aircraft");
  try {
    const r = await fetch("/api/aircraft");
    if (!r.ok) throw new Error("HTTP " + r.status);
    const d = await r.json();
    
    select.innerHTML = `<option value="">-- Select aircraft --</option>`;
    
    if (d.aircraft && d.aircraft.length > 0) {
      d.aircraft.forEach((ac) => {
        const option = document.createElement("option");
        option.value = ac.hex;
        const label = ac.callsign ? `${ac.callsign} (${ac.hex})` : ac.hex;
        option.textContent = label;
        select.appendChild(option);
      });
      select.disabled = false;
    } else {
      const option = document.createElement("option");
      option.textContent = "-- No aircraft detected --";
      option.disabled = true;
      select.appendChild(option);
    }
  } catch (e) {
    $("test-status").textContent = "Failed to load aircraft: " + e.message;
  }
}

$("restart").addEventListener("click", async () => {
  if (!confirm("Restart the device now?")) return;
  setStatus("Restarting…");
  try {
    await fetch("/api/restart", { method: "POST" });
  } catch (e) {
    /* expected: connection drops as the device reboots */
  }
  setStatus("Device is restarting — reconnect in a few seconds.", true);
});

$("view-aircraft").addEventListener("click", () => {
  window.open("/api/aircraft", "_blank");
});

$("wifi-reset").addEventListener("click", async () => {
  if (!confirm("Erase WiFi credentials and reboot into setup AP mode?")) return;
  setStatus("Resetting WiFi…");
  try {
    await fetch("/api/wifi/reset", { method: "POST" });
  } catch (e) {
    /* expected: connection drops as the device reboots */
  }
  setStatus("WiFi cleared — connect to the PlaneRadar-Setup AP to reconfigure.", true);
});

$("device-reset").addEventListener("click", async () => {
  if (!confirm("Reset the device and clear all settings?")) return;
  if (!confirm("⚠️ WARNING: This cannot be undone. Are you absolutely sure?")) return;
  setStatus("Resetting device…");
  try {
    await fetch("/api/device/reset", { method: "POST" });
  } catch (e) {
    /* expected: connection drops as the device reboots */
  }
  setStatus("Device reset — reconnect in a few seconds.", true);
});

$("test-aircraft").addEventListener("change", async () => {
  const hex = $("test-aircraft").value;
  $("test-status").textContent = "";
  
  if (!hex) {
    // Clear test
    try {
      const r = await fetch("/api/emergency/test", {
        method: "POST",
        headers: { "Content-Type": "application/x-www-form-urlencoded" },
        body: "hex="
      });
      if (r.ok) {
        $("test-status").textContent = "Test cleared";
        $("test-clear").disabled = true;
      }
    } catch (e) {
      $("test-status").textContent = "Failed to clear: " + e.message;
    }
    return;
  }
  
  // Set test emergency
  try {
    const r = await fetch("/api/emergency/test", {
      method: "POST",
      headers: { "Content-Type": "application/x-www-form-urlencoded" },
      body: "hex=" + encodeURIComponent(hex)
    });
    if (r.ok) {
      const d = await r.json();
      $("test-status").textContent = "Testing emergency with " + hex + "...";
      $("test-clear").disabled = false;
    } else {
      const err = await r.text();
      $("test-status").textContent = "Error: " + err;
    }
  } catch (e) {
    $("test-status").textContent = "Failed to set test: " + e.message;
  }
});

$("test-clear").addEventListener("click", async () => {
  $("test-aircraft").value = "";
  $("test-aircraft").dispatchEvent(new Event("change"));
});

$("ota-check-latest").addEventListener("click", async () => {
  const btn = $("ota-check-latest");
  if (!btn) return;
  btn.disabled = true;
  try {
    await loadOtaLatestInfo();
  } finally {
    btn.disabled = false;
  }
});

$("ota-install-latest").addEventListener("click", async () => {
  const btn = $("ota-install-latest");
  if (!btn) return;
  if (!confirm("Install the latest firmware and required LittleFS files over Wi-Fi? The screen may flicker or go blank during the update. DO NOT REMOVE POWER. Keep the device powered and this page open until it restarts.")) {
    return;
  }

  btn.disabled = true;
  try {
    await installLatestOta();
    await loadOtaLatestInfo();
  } catch (e) {
    setOtaStatus("Latest install failed: " + e.message, false);
    setStatus("Latest OTA install failed: " + e.message, false);
  } finally {
    btn.disabled = false;
  }
});

$("ota-prompt-install").addEventListener("click", () => {
  $("ota-install-latest").click();
});

$("ota-prompt-skip").addEventListener("click", async () => {
  const btn = $("ota-prompt-skip");
  btn.disabled = true;
  try {
    await skipLatestOta();
  } catch (e) {
    setOtaStatus("Failed to skip release: " + e.message, false);
  } finally {
    btn.disabled = false;
  }
});

$("ota-upload").addEventListener("click", async () => {
  const input = $("ota-file");
  const button = $("ota-upload");
  const progressEl = $("ota-progress");
  const verifyUpload = !!($("ota-verify-upload") && $("ota-verify-upload").checked);
  if (!input || !button) return;

  const file = input.files && input.files[0];
  if (!file) {
    setOtaStatus("Choose a firmware .bin file first.", false);
    return;
  }
  if (!/\.bin$/i.test(file.name)) {
    setOtaStatus("Firmware file must end with .bin", false);
    return;
  }

  if (!confirm("Upload firmware over Wi-Fi now? The screen may flicker or go blank during the update. DO NOT REMOVE POWER. Keep the device powered and this page open until it restarts.")) {
    return;
  }

  button.disabled = true;
  if (progressEl) {
    progressEl.hidden = false;
    progressEl.value = 0;
  }

  try {
    let expectedSha = "";
    if (verifyUpload) {
      setOtaStatus("Computing SHA256 before upload...", undefined);
      expectedSha = await computeFileSha256Hex(file);
    }

    const result = await uploadFirmwareOverOta(file, expectedSha);
    const kb = Math.round((Number(result.bytes || 0) / 1024) * 10) / 10;
    setOtaStatus(
      "Upload complete (" + kb + " KB). Press Restart device to boot into the new firmware.",
      true
    );
    setStatus("OTA upload successful. Restart required.", true);
    startOtaAutoRebootCountdown(5, "Manual OTA upload complete");
  } catch (err) {
    setOtaStatus("OTA upload failed: " + err.message, false);
    setStatus("OTA upload failed: " + err.message, false);
  } finally {
    button.disabled = false;
  }
});

$("fs-upload").addEventListener("click", async () => {
  const input = $("fs-file");
  const button = $("fs-upload");
  const progressEl = $("fs-progress");
  if (!input || !button) return;

  const file = input.files && input.files[0];
  if (!file) {
    setFsStatus("Choose a littlefs.bin file first.", false);
    return;
  }
  if (!/\.bin$/i.test(file.name)) {
    setFsStatus("Filesystem file must end with .bin", false);
    return;
  }

  if (!confirm("Upload the filesystem image over Wi-Fi now? The screen may flicker or go blank during the update. DO NOT REMOVE POWER. Keep the device powered and this page open until it restarts.")) {
    return;
  }

  button.disabled = true;
  if (progressEl) {
    progressEl.hidden = false;
    progressEl.value = 0;
  }

  try {
    const result = await uploadFilesystemOverOta(file);
    const kb = Math.round((Number(result.bytes || 0) / 1024) * 10) / 10;
    setFsStatus(
      "Upload complete (" + kb + " KB). Press Restart device to remount web assets.",
      true
    );
    setStatus("Filesystem upload successful. Restart required.", true);
    startOtaAutoRebootCountdown(5, "Manual filesystem upload complete");
  } catch (err) {
    setFsStatus("Filesystem upload failed: " + err.message, false);
    setStatus("Filesystem upload failed: " + err.message, false);
  } finally {
    button.disabled = false;
  }
});

$("airlabs-save").addEventListener("click", async () => {
  const input = $("airlabs-key");
  const btn = $("airlabs-save");
  if (!input || !btn) return;

  const key = String(input.value || "").trim();
  if (!key) {
    setAirlabsStatus("Enter a key first, or use Clear AirLabs Key.", false);
    return;
  }

  btn.disabled = true;
  try {
    const r = await fetch("/api/adsb/settings", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ airlabsApiKey: key })
    });
    const payload = await r.json();
    if (!r.ok || !payload.ok) {
      throw new Error(payload.error || ("HTTP " + r.status));
    }
    input.value = "";
    await loadAdsbSettings();
    setStatus("AirLabs key saved to this device.", true);
  } catch (e) {
    setAirlabsStatus("Failed to save AirLabs key: " + e.message, false);
    setStatus("Failed to save AirLabs key: " + e.message, false);
  } finally {
    btn.disabled = false;
  }
});

$("airlabs-clear").addEventListener("click", async () => {
  const btn = $("airlabs-clear");
  if (!btn) return;
  if (!confirm("Clear the AirLabs API key from this device?")) {
    return;
  }

  btn.disabled = true;
  try {
    const r = await fetch("/api/adsb/settings", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ clearAirlabsKey: true })
    });
    const payload = await r.json();
    if (!r.ok || !payload.ok) {
      throw new Error(payload.error || ("HTTP " + r.status));
    }
    if ($("airlabs-key")) {
      $("airlabs-key").value = "";
    }
    await loadAdsbSettings();
    setStatus("AirLabs key cleared from this device.", true);
  } catch (e) {
    setAirlabsStatus("Failed to clear AirLabs key: " + e.message, false);
    setStatus("Failed to clear AirLabs key: " + e.message, false);
  } finally {
    btn.disabled = false;
  }
});

loadInfo();
loadAircraftList();
