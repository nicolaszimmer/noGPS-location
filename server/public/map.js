// SPDX-License-Identifier: AGPL-3.0-or-later
import {stays} from "./stays.js";
import {compare, during, read_gpx, route, sums} from "./track.js";

const $ = id => document.getElementById(id), map = L.map("map").setView([51, 10], 6), layer = L.featureGroup().addTo(map);
const tiles = L.tileLayer("https://tile.openstreetmap.org/{z}/{x}/{y}.png", {maxZoom: 19, attribution: "© <a href='https://www.openstreetmap.org/copyright'>OpenStreetMap</a>"}).addTo(map);
L.control.scale({imperial: false}).addTo(map);
const color = name => getComputedStyle($("map")).getPropertyValue(name).trim();
const NAMES = {"262-01": "Telekom", "262-02": "Vodafone", "262-03": "O2", "262-07": "O2", "262-23": "1&1", "232-01": "A1", "232-03": "Magenta", "232-05": "Drei", "228-01": "Swisscom", "228-02": "Sunrise", "228-03": "Salt",
  "234-10": "O2", "234-15": "Vodafone", "234-20": "Three", "234-30": "EE", "310-260": "T-Mobile", "310-410": "AT&T", "311-480": "Verizon"};
const clock = t => new Date(t * 1000).toLocaleTimeString([], {hour: "2-digit", minute: "2-digit"});
const day_of = t => { const d = new Date(t * 1000); return `${d.getFullYear()}-${String(d.getMonth() + 1).padStart(2, "0")}-${String(d.getDate()).padStart(2, "0")}`; };
const length = m => m < 1000 ? `${Math.round(m)} m` : `${(m / 1000).toFixed(1)} km`;
let devices = [], track = null;

async function ask(path, options) {
  const r = await fetch(path, options);
  if (r.status === 401) location = "/login";
  if (!r.ok) throw new Error((await r.json().catch(() => ({}))).error ?? r.statusText);
  return r.json();
}

// Each thing on the map knows to which line of the list it belongs. A circle (how sure it is) of a single observation only shows while that is chosen: all at once hide the map
let chosen = null;
function choose(k, move) {
  chosen = k;
  document.querySelectorAll("#stays button").forEach((b, i) => { b.setAttribute("aria-pressed", i === k); if (i === k) b.scrollIntoView({block: "nearest"}); });
  layer.eachLayer(l => {
    if (l.lines) { const here = l.lines.includes(k); l.setRadius(l.size + (here ? 3 : 0)), here && l.bringToFront(); }
    if (l.line === undefined) return;
    const on = l.line === k;
    if (l.is === "circle") l.setStyle({fillOpacity: on ? 0.35 : 0.12, weight: on ? 3 : 1});
    else if (l.is === "sure") l.setStyle({opacity: on ? 1 : 0, fillOpacity: on ? 0.15 : 0});
    else if (l.is === "off") l.setStyle({weight: on ? 4 : 2});
  });
  if (move) layer.eachLayer(l => l.line === k && ["circle", "sure"].includes(l.is) && map.fitBounds(l.getBounds(), {maxZoom: 15, padding: [30, 30]}));
}

function describe(s, off) {
  const time = document.createElement("strong"), what = document.createElement("span"), more = document.createElement("span");
  time.textContent = s.from === s.to ? clock(s.from) : `${clock(s.from)} – ${clock(s.to)}`;
  what.textContent = s.lat !== null ? [off && `${length(off.off)} off`, `within about ${length(s.radius)}`, `${s.stations} base station${s.stations > 1 ? "s" : ""}`].filter(Boolean).join(", ")
    : s.cells ? "no position: none of these cells is known by name and in the data" : "no cell heard";
  more.textContent = [`${s.cells} cell${s.cells === 1 ? "" : "s"}${s.networks.length ? `: ${[...new Set(s.networks.map(n => NAMES[n] ?? n))].join(", ")}` : ""}`, s.unsure > 60 && `time known to ${Math.ceil(s.unsure / 60)} min`,
    s.battery && `battery ${(s.battery / 1000).toFixed(2)} V`].filter(Boolean).join(" · ");
  return [time, what, more];
}

const add = (thing, line, is) => (Object.assign(thing, {line, is}).addTo(layer), thing);

let asked = 0;
async function show(same = false) {          // same: only drawn anew, what one looks at stays
  const device = $("device").value, [y, m, d] = $("day").value.split("-").map(Number), at = (id, more) => { const [h, min] = ($(id).value || (more ? "23:59" : "00:00")).split(":").map(Number); return new Date(y, m - 1, d, h, min + more) / 1000; };
  if (!device || !d) return;
  const mine = ++asked, from = at("from", 0), to = at("to", 1), came = to > from ? await ask(`/api/track?${new URLSearchParams({device, from, to})}`) : [];
  if (mine !== asked) return;           // another question has overtaken this one
  const seen = track && $("during").checked ? during(came, track) : came, way = $("route").checked ? route(seen) : [];
  const each = $("view").elements.as.value === "each", off = track ? compare(seen, track) : [], list = each ? seen.map(o => stays([o])[0]) : stays(seen), placed = seen.filter(o => o.lat !== null).length;
  const estimate = color("--estimate"), truth = color("--truth"), ring = color("--ring");
  const places = new Map();
  const line = (points, of) => { if (points.length > 1) for (const [c, weight] of [[ring, 7], [of, 4]]) L.polyline(points.map(p => [p.lat, p.lon]), {color: c, weight, interactive: false}).addTo(layer); };
  layer.clearLayers(), $("stays").replaceChildren();
  if (track) {
    line(track.filter(p => p.t >= from && p.t < to), truth);
  }
  if (!each) L.polyline(list.filter(s => s.lat !== null).map(s => [s.lat, s.lon]), {color: estimate, weight: 2, dashArray: "4 6", interactive: false}).addTo(layer);
  if (each) seen.forEach((o, k) => off[k] && add(L.polyline([[o.lat, o.lon], [off[k].here.lat, off[k].here.lon]], {color: color("--off"), weight: 2, interactive: false}), k, "off"));
  if (each) way.forEach(piece => line(piece, estimate));
  list.forEach((s, k) => {
    if (s.lat !== null && !each) add(L.circle([s.lat, s.lon], {radius: s.radius, color: estimate, weight: 1, fillOpacity: 0.12}), k, "circle").on("click", () => choose(k));
    if (s.lat !== null && each) {
      add(L.circle([s.lat, s.lon], {radius: s.radius, color: estimate, weight: 2, opacity: 0, fillOpacity: 0, interactive: false}), k, "sure");
      const place = `${s.lat} ${s.lon}`;
      places.has(place) ? places.get(place).push(k) : places.set(place, [k]);
    }
    const li = document.createElement("li"), b = document.createElement("button");
    b.append(...describe(s, each && off[k])), b.setAttribute("aria-pressed", "false"), b.addEventListener("click", () => choose(k, true)), li.append(b), $("stays").append(li);
  });
  // Where the same stations are heard the position is the same: one dot, the bigger the more there are. A click goes from one to the next
  for (const lines of places.values()) {
    const s = list[lines[0]], size = 6 + Math.min(8, 2 * Math.log2(lines.length)), dot = L.circleMarker([s.lat, s.lon], {radius: size, color: ring, weight: 2, fillColor: estimate, fillOpacity: 1}).addTo(layer);
    Object.assign(dot, {lines, size}).on("click", () => choose(lines[(lines.indexOf(chosen) + 1) % lines.length]));
    dot.bindTooltip(lines.length > 1 ? `${lines.length} observations here, ${clock(s.from)} to ${clock(list[lines.at(-1)].from)}` : [clock(s.from), off[lines[0]] && `${length(off[lines[0]].off)} off`].filter(Boolean).join(": "));
  }
  const all = sums(seen, off), drawn = way.flat(), by_way = each && track ? sums(drawn, compare(drawn, track)) : null;
  $("summary").textContent = [seen.length ? `${seen.length} observation${seen.length === 1 ? "" : "s"}, ${placed} with a position.` : "Nothing at this time.",
    track && (all ? `${all.count} beside the GPS track: half within ${length(all.half)}, 68 % within ${length(all.most)}, 90 % within ${length(all.nearly_all)}, the farthest ${length(all.farthest)} off. ${Math.round(100 * all.inside)} % are inside their circle.`
      : "None of them was made while the GPS track was recorded."),
    by_way && `The way drawn from them: half within ${length(by_way.half)}, 90 % within ${length(by_way.nearly_all)}.`, came.length > seen.length && `${came.length - seen.length} more before or after the track.`].filter(Boolean).join(" ");
  $("legend").hidden = !(each || track), $("legend").querySelectorAll(".line, .off").forEach(i => { i.parentElement.hidden = !track || (i.className === "off" && !each); });
  $("legend").querySelector(".way").parentElement.hidden = !each || !way.some(piece => piece.length > 1), $("route").disabled = !each;
  if (same) return chosen !== null && choose(chosen);
  chosen = null;
  // All that can be seen: the circle of a single observation only shows while that is chosen
  const bounds = L.latLngBounds([]);
  layer.eachLayer(l => { if (l.is !== "sure") bounds.extend(l.getBounds ? l.getBounds() : l.getLatLng()); });
  if (bounds.isValid()) map.fitBounds(bounds, {maxZoom: 16, padding: [30, 30]});
}

const fail = e => { $("summary").textContent = e.message; };
const step = days => { const [y, m, d] = $("day").value.split("-").map(Number); $("day").value = day_of(new Date(y, m - 1, d + days) / 1000), show().catch(fail); };
$("before").addEventListener("click", () => step(-1)), $("after").addEventListener("click", () => step(1));
for (const id of ["day", "from", "to"]) $(id).addEventListener("change", () => show().catch(fail));
$("view").addEventListener("submit", e => e.preventDefault());
document.querySelectorAll("[name=as]").forEach(r => r.addEventListener("change", () => show().catch(fail)));
$("tiles").addEventListener("change", () => { const on = $("tiles").checked; on ? tiles.addTo(map) : tiles.remove(), $("map").classList.toggle("plain", !on), show(true).catch(fail); });
for (const id of ["route", "during"]) $(id).addEventListener("change", () => show(id === "route").catch(fail));
matchMedia("(prefers-color-scheme: dark)").addEventListener("change", () => show(true).catch(fail));
const minutes = t => { const d = new Date(t * 1000); return `${String(d.getHours()).padStart(2, "0")}:${String(d.getMinutes()).padStart(2, "0")}`; };
$("gpx").addEventListener("change", async () => {
  const file = $("gpx").files[0];
  if (!file) return;
  try {
    track = read_gpx(await file.text());
    // The day of the track, and its time; to the second that is what "during" does
    const first = track[0].t, last = track.at(-1).t, one_day = day_of(first) === day_of(last);
    $("day").value = day_of(first), $("from").value = one_day ? minutes(first) : "00:00", $("to").value = one_day ? minutes(last) : "23:59";
    $("view").elements.as.value = "each", $("during").checked = true, $("no-gpx").hidden = $("only").hidden = false;
    await show();
  } catch (e) { fail(e); }
});
$("no-gpx").addEventListener("click", () => { track = null, $("gpx").value = "", $("no-gpx").hidden = $("only").hidden = true, $("from").value = "00:00", $("to").value = "23:59", show().catch(fail); });
const newest = () => { const d = devices.find(x => x.name === $("device").value); $("day").value = day_of(d?.last ?? Date.now() / 1000); };
$("device").addEventListener("change", () => (newest(), show().catch(fail)));
$("delete").addEventListener("click", async () => {
  const device = $("device").value;
  if (!device || !confirm(`Delete all observations of ${device} from the server? This cannot be undone.`)) return;
  await ask(`/api/track?${new URLSearchParams({device})}`, {method: "DELETE"}).then(() => show()).catch(fail);
});

ask("/api/devices").then(async r => {
  // Who else's data the positions rest on, as its licence wants
  const used = await fetch("/sources.json").then(r => r.ok ? r.json() : [], () => []), link = (text, href) => Object.assign(document.createElement("a"), {textContent: text, href, rel: "noreferrer"});
  for (const s of used.filter((s, k) => used.findIndex(o => o.source === s.source) === k))
    $("sources").append(`Combined with newer places from `, link(s.source, s.url), ` (`, link(s.license, s.license_url), `): ${used.filter(o => o.source === s.source).map(o => o.country).join(", ")}.`);
  devices = r.devices, $("beacondb").hidden = !r.beacondb, $("keep").textContent = r.keep_days > 0 ? `Observations are deleted after ${r.keep_days} days.` : "Observations are kept until you delete them.";
  $("device").replaceChildren(...devices.map(d => new Option(d.name, d.name)));
  const last = [...devices].sort((a, b) => (b.last ?? 0) - (a.last ?? 0))[0];
  if (last) $("device").value = last.name;
  newest();
  return devices.length ? show() : fail(new Error("No device yet: see the README"));
}).catch(fail);
