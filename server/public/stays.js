// SPDX-License-Identifier: AGPL-3.0-or-later
// Observations in a row at the same place are one stay. The same place: nearer to its middle than the smaller circle is wide from there. One without a position belongs to
// the stay before it if that goes on afterwards.
import {metres} from "./track.js";

export function stays(seen) {
  const out = [];
  for (const o of seen) {
    const heard = o.cells.filter(c => !c.missing), last = out.at(-1), before = out.at(-2);
    const same = s => s && (s.lat === null) === (o.lat === null) && (o.lat === null || metres(s, o) < Math.min(s.radius, o.radius));
    let s = last;
    if (o.lat !== null && last?.lat === null && same(before) && last.to - last.from < 1800) out.pop(), s = before;      // a short silence
    else if (!same(last)) out.push(s = {from: o.at, lat: o.lat, lon: o.lon, radius: o.radius, count: 0, networks: [], cells: 0, stations: 0, unsure: 0});
    if (o.lat !== null) {       // the middle of all; the circle of the best
      const n = s.count + 1;
      s.lat += (o.lat - s.lat) / n, s.lon += (o.lon - s.lon) / n, s.radius = Math.min(s.radius, o.radius);
    }
    s.to = o.at, s.count++, s.cells = Math.max(s.cells, heard.length), s.stations = Math.max(s.stations, o.stations ?? 0), s.unsure = Math.max(s.unsure, o.at_latest - o.at);
    if (o.battery_mv) s.battery = o.battery_mv;
    for (const c of heard) if (c.plmn && !s.networks.includes(c.plmn)) s.networks.push(c.plmn);
  }
  return out;
}
