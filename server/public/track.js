// SPDX-License-Identifier: AGPL-3.0-or-later
// A GPS track beside the Pico's positions: how far off were they? All of it stays in the browser, the track is not sent to the server.
export const metres = (a, b) => Math.hypot((a.lat - b.lat) * 111195, (a.lon - b.lon) * 111195 * Math.cos(a.lat * Math.PI / 180));

// The points of a GPX file that have a time, in order
export function read_gpx(text) {
  const out = [];
  for (const [, attributes, inside] of text.matchAll(/<trkpt\b([^>]*)>([\s\S]*?)<\/trkpt>/g)) {
    const [lat, lon] = ["lat", "lon"].map(k => Number(attributes.match(new RegExp(`\\b${k}\\s*=\\s*["']([^"']+)["']`))?.[1] ?? NaN)), t = Date.parse(inside.match(/<time>\s*([^<]+?)\s*<\/time>/)?.[1] ?? "") / 1000;
    if (Math.abs(lat) <= 90 && Math.abs(lon) <= 180 && Number.isFinite(t)) out.push({t, lat, lon});
  }
  if (out.length < 2) throw new Error("no GPS track with times in this file: a GPX file is needed");
  return out.sort((a, b) => a.t - b.t);
}

// Where one was at that time. Nowhere if the track has a gap there, unless it goes on at the same place: many watches note nothing while one stands still.
export function where(track, t) {
  if (!(t >= track[0].t && t <= track.at(-1).t)) return null;
  let low = 0, high = track.length - 1;
  while (high - low > 1) { const mid = (low + high) >> 1; if (track[mid].t <= t) low = mid; else high = mid; }
  const a = track[low], b = track[high], part = b.t > a.t ? (t - a.t) / (b.t - a.t) : 0;
  return b.t - a.t > 60 && metres(a, b) > 100 && part > 0 && part < 1 ? null : {lat: a.lat + (b.lat - a.lat) * part, lon: a.lon + (b.lon - a.lon) * part};
}

// An observation takes 40 to 80 s, and the server knows only when it began: so the place in the middle of that. If its time is not known to a minute, there is no answer.
export const MIDDLE_S = 30;
// Those that were made while the track was recorded: at home before and after that a Pico goes on observing
export const during = (seen, track) => seen.filter(o => o.at + MIDDLE_S >= track[0].t && o.at + MIDDLE_S <= track.at(-1).t);
export function compare(seen, track) {
  return seen.map(o => {
    const here = o.lat === null || o.at_latest - o.at > 60 ? null : where(track, o.at + MIDDLE_S);
    return here && {here, off: metres(o, here)};
  });
}

// The way that the observations tell: each place is the middle of those around it in time, the nearer and the surer the more. That takes out some of the jumping: on both walks of research/README.md it
// was in the mean nearer to the true way than the single positions, by 5 to 28 m with SMOOTH_S from 60 to 180. With more it cuts the corners of a short way. After half an hour without a position a new piece begins.
export const SMOOTH_S = 120, PAUSE_S = 1800;
export function route(seen) {
  const pieces = [];
  for (const o of seen) if (o.lat !== null && o.at_latest - o.at <= 60) { const last = pieces.at(-1); last && o.at - last.at(-1).at <= PAUSE_S ? last.push(o) : pieces.push([o]); }
  return pieces.map(some => some.map(o => {
    let all = 0, lat = 0, lon = 0;
    for (const x of some) { const w = Math.exp(-(((x.at - o.at) / SMOOTH_S) ** 2) / 2) / x.radius; all += w, lat += w * x.lat, lon += w * x.lon; }
    return {...o, lat: lat / all, lon: lon / all};
  }));
}

export function sums(seen, compared) {
  const off = compared.filter(Boolean).map(c => c.off).sort((a, b) => a - b), part = p => off[Math.min(off.length - 1, Math.ceil(p * off.length) - 1)];
  return off.length ? {count: off.length, half: part(0.5), most: part(0.68), nearly_all: part(0.9), farthest: off.at(-1), inside: compared.filter((c, k) => c && c.off <= seen[k].radius).length / off.length} : null;
}
