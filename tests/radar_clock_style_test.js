"use strict";

const assert = require("assert");
const fs = require("fs");
const vm = require("vm");

const elements = new Map();
function element(id) {
  if (!elements.has(id)) {
    elements.set(id, {
      value: "",
      checked: false,
      disabled: false,
      style: {},
      classList: { toggle() {} },
      addEventListener() {},
    });
  }
  return elements.get(id);
}

let posted;
const settings = {
  lat: 1, lon: 2, elevFt: 3, rangeIndex: 1,
  clockFlip: true, clockDigital: false, clock24Hour: true, flipClockColor: "#3a82f0",
  airportCategoryMask: 9,
};
const context = {
  document: {
    getElementById: element,
    querySelectorAll: () => [],
    querySelector: (selector) =>
      selector === 'input[name="displayMode"]:checked' ? { value: "clock" } : null,
  },
  fetch: async (_url, options) => {
    if (options) posted = JSON.parse(options.body);
    return { ok: true, json: async () => settings };
  },
};
element("rangeIndex").options = [];
vm.createContext(context);
vm.runInContext(fs.readFileSync("web/radar.js", "utf8"), context);

(async () => {
  await context.load();
  assert.strictEqual(element("clockStyleFlip").checked, true);
  assert.strictEqual(element("clockStyleDigital").checked, false);
  assert.strictEqual(element("clockStyleAnalog").checked, false);
  assert.strictEqual(element("flipClockColor").value, "#3a82f0");
  assert.strictEqual(element("clockSweepText").textContent, "Show seconds");
  assert.strictEqual(element("clock24Hour").disabled, false);
  assert.strictEqual(element("tempUnit").disabled, true);
  assert.strictEqual(element("airportPrivate").checked, true);
  assert.strictEqual(element("airportHeliport").checked, false);
  assert.strictEqual(element("airportTurf").checked, true);

  context.showNearbyAirportsStatus({
    showRunways: true, nearbyAirportsStatus: "error", nearbyAirportsError: "HTTP 429",
  });
  assert.match(element("nearbyAirportsStatus").textContent, /HTTP 429/);
  context.showNearbyAirportsStatus({
    showRunways: true, nearbyAirportsStatus: "ready",
    nearbyAirportsCount: 3, nearbyRunwaysCount: 4,
  });
  assert.match(element("nearbyAirportsStatus").textContent, /3 airports, 4 runways/);

  element("flipClockColor").value = "#ab1256";
  await context.save({ preventDefault() {} });
  assert.strictEqual(posted.clockFlip, true);
  assert.strictEqual(posted.clockDigital, false);
  assert.strictEqual(posted.clock24Hour, true);
  assert.strictEqual(posted.flipClockColor, "#ab1256");
  assert.strictEqual(posted.clockSweep, true);
  assert.strictEqual(posted.airportCategoryMask, 9);

  element("clockSweep").checked = false;
  await context.save({ preventDefault() {} });
  assert.strictEqual(posted.clockSweep, false);

  element("clock24Hour").checked = false;
  await context.save({ preventDefault() {} });
  assert.strictEqual(posted.clockFlip, true);
  assert.strictEqual(posted.clock24Hour, false);

  settings.clockFlip = false;
  settings.clockDigital = true;
  await context.load();
  assert.strictEqual(element("clockStyleFlip").checked, false);
  assert.strictEqual(element("clockStyleDigital").checked, true);
  assert.strictEqual(element("clockSweepText").textContent, "Sweep second hand");
  assert.strictEqual(element("tempUnit").disabled, false);

  settings.clockDigital = false;
  delete settings.flipClockColor;
  await context.load();
  assert.strictEqual(element("clockStyleAnalog").checked, true);
  assert.strictEqual(element("clock24Hour").disabled, true);
  assert.strictEqual(element("flipClockColor").value, "#fafafa");

  const radarHtml = fs.readFileSync("web/radar.html", "utf8");
  assert.match(radarHtml, /id="clockStyleDigital" value="digital"> Digital<\/label>/);
  assert.match(radarHtml, /<label for="flipClockColor">Flip clock digit color<\/label>/);
  assert.match(radarHtml, /id="flipClockColor" type="color"/);

  const history = fs.readFileSync("web/history.js", "utf8");
  const start = history.indexOf("function buildRadarPostBody()");
  const end = history.indexOf("async function loadRadarSettings()", start);
  assert(start >= 0 && end > start);
  const historyContext = { radarSettings: { clockFlip: true, clockDigital: false } };
  vm.createContext(historyContext);
  vm.runInContext(history.slice(start, end), historyContext);
  assert.strictEqual(historyContext.buildRadarPostBody().clockFlip, true);
  assert.strictEqual("flipClockColor" in historyContext.buildRadarPostBody(), false);
})().catch((error) => {
  console.error(error);
  process.exitCode = 1;
});
