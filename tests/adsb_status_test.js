"use strict";

const assert = require("assert");
const fs = require("fs");
const vm = require("vm");

const source = fs.readFileSync("web/device.js", "utf8");
const start = source.indexOf("function troubleshootSummary(");
const end = source.indexOf("async function loadInfo()", start);
assert(start >= 0 && end > start);
const host = { innerHTML: "" };
const context = {
  $: () => host,
  escapeHtml: String,
  formatRangeLabel: () => "range",
  formatSinceBootTimestampAgo: () => "never"
};
vm.createContext(context);
vm.runInContext(source.slice(start, end), context);

const adsb = {
  successful_responses: 1,
  has_aircraft_snapshot: true,
  aircraft_snapshot_age_sec: 15,
  aircraft_snapshot_stale: true
};
assert.strictEqual(context.troubleshootSummary({ adsb }).tone, "warn");
context.renderAdsbTroubleshooting({ adsb }, {});
assert(host.innerHTML.includes("15s ago (stale)"));

adsb.aircraft_snapshot_age_sec = 14;
adsb.aircraft_snapshot_stale = false;
assert.strictEqual(context.troubleshootSummary({ adsb }).tone, "ok");
context.renderAdsbTroubleshooting({ adsb }, {});
assert(host.innerHTML.includes("14s ago"));
assert(!host.innerHTML.includes("(stale)"));

adsb.has_aircraft_snapshot = false;
context.renderAdsbTroubleshooting({ adsb }, {});
assert(host.innerHTML.includes("Last Usable Aircraft Data</dt><dd>never"));
