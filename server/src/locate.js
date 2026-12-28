// SPDX-License-Identifier: AGPL-3.0-or-later
// A rough position from the cells heard, as pi5scan/locate.py does it: the base stations are looked up in the packed files of cells/, and the position is
// the point nearest to all of them. See there for the file's format and research/README.md for how well it works. Cells that were only heard, with nothing
// known but their number, make it better: heard.js.
import {DENSE, NEARBY_S, at_rest, estimate, joined, linked, names} from "./heard.js";

const HEAD = 512, NEAR = 9000, M_PER_DEG = 111195, REACH = [430, 430, 720, 1100, 2000, 2700, 5500], HELP = 20, SPARSE = 8000;
export const COUNTRIES = {262: "DE", 232: "AT", 228: "CH", 234: "GB", 235: "GB", 310: "US", 311: "US", 312: "US", 313: "US", 314: "US", 315: "US", 316: "US"};

export class Stations {
  constructor(buffer) {
    const v = this.view = new DataView(buffer), text = new TextDecoder();
    this.count = v.getUint32(8, true);
    if (text.decode(new Uint8Array(buffer, 0, 8)) !== "LTECELL1" || buffer.byteLength !== HEAD + 8 * this.count) throw new Error("not a station file");
    [this.south, this.west, this.height, this.width] = [12, 16, 20, 24].map(at => v.getFloat32(at, true));
    this.networks = text.decode(new Uint8Array(buffer, 28, HEAD - 28)).replace(/\0+$/, "").split(" ");
    this.dense = new Map();
  }

  // 8 bytes: network 6 bits, station 20, latitude 17, longitude 18, class 3. The upper 26 are the key; numbers are exact up to 53 bits only, so in halves.
  find(network, number) {
    const net = this.networks.indexOf(network), key = net * 2 ** 20 + number;
    if (net < 0) return null;
    let low = 0, high = this.count;
    while (low < high) {
      const mid = (low + high) >> 1;
      if (this.view.getUint32(HEAD + 8 * mid + 4, true) >>> 6 < key) low = mid + 1; else high = mid;
    }
    if (low === this.count) return null;
    const lower = this.view.getUint32(HEAD + 8 * low, true), upper = this.view.getUint32(HEAD + 8 * low + 4, true);
    if (upper >>> 6 !== key) return null;
    return {network, number, ...this.place(low), reach: REACH[lower & 7]};
  }

  place(k) {
    const lower = this.view.getUint32(HEAD + 8 * k, true), upper = this.view.getUint32(HEAD + 8 * k + 4, true);
    return {lat: this.south + ((upper & 63) * 2 ** 11 + (lower >>> 21) + 0.5) / 2 ** 17 * this.height, lon: this.west + ((lower >>> 3 & 0x3ffff) + 0.5) / 2 ** 18 * this.width};
  }

  // How densely the stations of a network stand at a place: m to the third nearest one, 100 to SPARSE. The same for some 280 m around, as it is asked for often
  spacing(network, lat, lon) {
    const a = Math.floor(lat * 400 + 0.5), b = Math.floor(lon * 260 + 0.5), key = a * 100000 + b;
    if (!this.dense.has(network)) this.dense.set(network, {known: new Map(), tiles: new Map()});
    const {known, tiles} = this.dense.get(network);
    let out = known.get(key);
    if (out !== undefined) return out;
    // The stations of some 20 km around, all at once
    const east = M_PER_DEG * Math.cos(a / 400 * Math.PI / 180), i = Math.floor(a / 80), j = Math.floor(b / 80), tile = i * 100000 + j;
    if (!tiles.has(tile)) {
      const net = this.networks.indexOf(network), some = [], up = SPARSE / M_PER_DEG, side = SPARSE / east;
      const from = n => { let low = 0, high = this.count; while (low < high) { const mid = (low + high) >> 1; if (this.view.getUint32(HEAD + 8 * mid + 4, true) >>> 26 < n) low = mid + 1; else high = mid; } return low; };
      if (net >= 0) for (let k = from(net), end = from(net + 1); k < end; k++) {
        const s = this.place(k);
        if (s.lat > i / 5 - up && s.lat < (i + 1) / 5 + up && s.lon > j * 4 / 13 - side && s.lon < (j + 1) * 4 / 13 + side) some.push(s);
      }
      tiles.set(tile, some);
    }
    let one = Infinity, two = Infinity, three = SPARSE ** 2;
    for (const s of tiles.get(tile)) {
      const d = ((s.lat - a / 400) * M_PER_DEG) ** 2 + ((s.lon - b / 260) * east) ** 2;
      if (d < one) three = two, two = one, one = d; else if (d < two) three = two, two = d; else if (d < three) three = d;
    }
    known.set(key, out = Math.min(SPARSE, Math.max(100, Math.sqrt(three))));
    return out;
  }
}

// Weiszfeld's method for the geometric median; a surer station counts more
export function combine(stations) {
  if (!stations.length) return null;
  const {lat: lat0, lon: lon0} = stations[0], east = M_PER_DEG * Math.cos(lat0 * Math.PI / 180);
  const points = stations.map(s => ({x: (s.lon - lon0) * east, y: (s.lat - lat0) * M_PER_DEG, reach: s.reach}));
  let x = 0, y = 0;
  for (let step = 0; step < 40; step++) {
    const w = points.map(p => 1 / p.reach / (step ? Math.max(Math.hypot(p.x - x, p.y - y), 30) : 1)), all = w.reduce((a, b) => a + b);
    [x, y] = ["x", "y"].map(c => points.reduce((sum, p, i) => sum + w[i] * p[c], 0) / all);
  }
  const near = Math.min(...points.map(p => p.reach)), apart = points.map(p => Math.hypot(p.x - x, p.y - y)).sort((a, b) => a - b)[points.length >> 1];
  return {lat: lat0 + y / M_PER_DEG, lon: lon0 + x / east, radius: Math.round((points.length > 1 ? Math.hypot(near, apart / 2) : near) / 10) * 10};
}

// What beaconDB (beacondb.net) knows about a cell. It answers for exactly this cell or not at all, with the middle of where it has been reported, and as accuracy
// how far these places lie apart: 50 m if it was one. That says little about the station: of 19,000 German cells with a single report 68 % were reported within 2.2 km of
// theirs, and the Pico is somewhere around it, too. So at least 2.5 km. What has been reported from all over a country is of no use. undefined: no answer, so perhaps
// another time.
export async function ask_beacondb(url, c) {
  const [mobileCountryCode, mobileNetworkCode] = c.plmn.split("-").map(Number);
  try {
    const r = await fetch(url, {method: "POST", redirect: "manual", signal: AbortSignal.timeout(5000), headers: {"content-type": "application/json", "user-agent": "lte-cell-lookup/1.0"},
      body: JSON.stringify({considerIp: false, cellTowers: [{radioType: "lte", mobileCountryCode, mobileNetworkCode, locationAreaCode: c.tac, cellId: c.cell_id}]})});
    if (r.status === 404) return null;
    if (!r.ok) return undefined;
    const {location: {lat, lng}, accuracy} = await r.json();
    if (![lat, lng, accuracy].every(Number.isFinite) || Math.abs(lat) > 90 || Math.abs(lng) > 180) return undefined;
    return accuracy > 10000 ? null : {lat, lon: lng, reach: Math.max(2500, accuracy)};
  } catch {
    return undefined;
  }
}

// The base stations of the cells that were read; every one counts once. cells: with plmn and cell_id, as the Pico's log has them. load(country): its Stations, or null. ask(cell): where else to
// look for what is not in there, or null.
export async function stations_read(cells, load, ask = null) {
  const found = new Map(), unknown = new Set();
  for (const c of cells) {
    if (!c.plmn || !c.cell_id || c.missing) continue;
    const number = Math.floor(c.cell_id / 256), key = `${c.plmn} ${number}`;
    if (found.has(key)) continue;
    const country = COUNTRIES[c.plmn.split("-")[0]], one = (country ? (await load(country))?.find(c.plmn, number) : null) ?? (ask ? await ask(c) : null);
    if (one) found.set(key, {network: c.plmn, ...one}), unknown.delete(key); else unknown.add(key);
  }
  const known = [...found.values()];
  return {found, known, unknown: unknown.size, place: combine(known)};
}

// What the other cells say, near a place. numbered(cell): stations that may have sent a cell without a message, wherever they are, or null; nothing says that it was one of them. heard: these, for
// each such cell. timed: for each carrier with several cells when each was heard, and the stations.
export async function stations_heard(cells, found, place, numbered = null) {
  const heard = [], carriers = new Map(), east = M_PER_DEG * Math.cos(place.lat * Math.PI / 180);
  const with_time = (c, read, stations) => {
    if (c.after_us === undefined || !stations.length) return;
    if (!carriers.has(c.earfcn)) carriers.set(c.earfcn, []);
    carriers.get(c.earfcn).push({at: c.after_us, read, stations});
  };
  for (const c of cells) {
    if (c.missing || c.unconfirmed) continue;
    if (c.plmn) { with_time(c, true, [found.get(`${c.plmn} ${Math.floor(c.cell_id / 256)}`)].filter(Boolean)); continue; }
    const stations = numbered ? await numbered(c, s => Math.hypot((s.lat - place.lat) * M_PER_DEG, (s.lon - place.lon) * east) < NEAR) : [];
    if (stations.length) heard.push(stations);
    with_time(c, false, stations);
  }
  return {heard, timed: [...carriers.values()].filter(l => l.length > 1)};
}

// How densely the stations of a network stand somewhere, for heard.js: from the files of these stations' countries. Without one, as where the tables come from
const spacings = load => async (...lists) => {
  const files = new Map();
  for (const n of new Set(lists.flat(2).map(s => s.network))) files.set(n, n && COUNTRIES[n.split("-")[0]] ? await load(COUNTRIES[n.split("-")[0]]) : null);
  return (network, lat, lon) => files.get(network)?.spacing?.(network, lat, lon) ?? DENSE;
};

const nowhere = unknown => ({lat: null, lon: null, radius: null, stations: 0, unknown, near: 0});
// One observation by itself, or several that were joined
export async function locate(cells, load, ask = null, numbered = null, spacing = spacings(load)) {
  const {found, known, unknown, place} = await stations_read(cells, load, ask);
  if (!place) return nowhere(unknown);
  const {heard, timed} = await stations_heard(cells, found, place, numbered);
  return {...(known.length > 1 || heard.length ? estimate(place, known, heard, timed, await spacing(known, heard)) : place), stations: known.length, unknown, near: heard.length};
}

// Observations of one start of the Pico, in order, each with seconds and cells: where was each? See heard.js, at_rest. wanted(o): whether anybody asks for this one; the others only help
export async function locate_all(list, load, ask = null, numbered = null, wanted = () => true) {
  const out = list.map(() => null), done = new Map(), on_the_way = [], spacing = spacings(load);
  const near = k => {
    const around = [];
    for (let i = k - 1; i >= 0 && list[k].seconds - list[i].seconds <= NEARBY_S; i--) around.unshift(list[i]);
    for (let i = k + 1; i < list.length && list[i].seconds - list[k].seconds <= NEARBY_S; i++) around.push(list[i]);
    return around;
  };
  const together = async k => {
    const cells = joined(list[k], near(k)), key = JSON.stringify(cells.map(c => [c.earfcn, c.pci, c.plmn, c.tac, c.cell_id, c.after_us]).sort());
    if (!done.has(key)) done.set(key, await locate(cells, load, ask, numbered, spacing));  // at one place it is often the same
    return done.get(key);
  };
  for (const [k, o] of list.entries()) if (wanted(o)) at_rest(o, near(k)) ? out[k] = await together(k) : on_the_way.push(k);
  // Only the stretches on the way and what is around them, without a gap of half an hour
  const asked = new Set(on_the_way);
  for (let a = 0; a < on_the_way.length;) {
    let from = on_the_way[a], to = from;
    while (a < on_the_way.length && on_the_way[a] - to <= 2 * HELP) to = on_the_way[a++];
    const joins = (i, j) => list[j] && list[i] && Math.abs(list[i].seconds - list[j].seconds) <= NEARBY_S, first = from, last = to;
    while (first - from < HELP && joins(from, from - 1)) from--;
    while (to - last < HELP && joins(to, to + 1)) to++;
    for (let begin = from; begin <= to;) {
      let end = begin;
      while (end < to && joins(end, end + 1)) end++;
      const some = [];
      for (let k = begin; k <= end; k++) some.push({k, ...await stations_read(list[k].cells, load, ask)});
      begin = end + 1;
      if (some.filter(s => s.place).length < 2) {        // nothing to link
        for (const s of some) if (asked.has(s.k)) out[s.k] = await together(s.k);
        continue;
      }
      const chain = [];
      let here = some.find(s => s.place)?.place;
      for (const s of some) {
        here = s.place ?? here;
        const {seconds, cells} = list[s.k];
        chain.push({seconds, names: names(cells), around: s.place, known: s.known, ...(here ? await stations_heard(cells, s.found, here, numbered) : {heard: [], timed: []})});
      }
      linked(chain, await spacing(...chain.map(o => [...o.known, ...o.heard.flat()]))).forEach((p, i) => { const s = some[i]; if (asked.has(s.k)) out[s.k] = p ? {...p, stations: s.known.length, unknown: s.unknown, near: chain[i].heard.length} : nowhere(s.unknown); });
    }
  }
  return out;
}
