// SPDX-License-Identifier: AGPL-3.0-or-later
// How far away are stations read, or only heard? That depends on how densely they stand. Learned from the first six days of what heard.py writes; the tables of server/src/heard.js come from here.
//     python3 research/heard.py Vienna-full-4G-5G-dataset-v1.0.5.zip | node research/distances.mjs
import {execFileSync} from "node:child_process";
import {readFileSync} from "node:fs";
import {Stations} from "../server/src/locate.js";

const b = execFileSync("python3", ["-c", "import lzma,sys; sys.stdout.buffer.write(lzma.open(sys.argv[1]).read())", new URL("../cells/AT.bin.xz", import.meta.url).pathname], {maxBuffer: 2 ** 26});
const file = new Stations(b.buffer.slice(b.byteOffset, b.byteOffset + b.length)), places = JSON.parse(readFileSync(0)), days = [...new Set(places.map(p => p[0]))].sort();
// Operator B has two networks and stations of the same number in both, so it is left out
const NETWORKS = {A: "232-01", C: "232-03"}, READ = -4, HEARD = -10, M = 111195, EDGES = [0, 200, 400, 600, 800, 1000, 1300, 1700, 2200, 3000, 4000, 6000, 9000, 30000];
const all = {};
for (let k = 0; k < file.count; k++) {
  const n = file.networks[file.view.getUint32(512 + 8 * k + 4, true) >>> 26], number = file.view.getUint32(512 + 8 * k + 4, true) >>> 6 & 0xfffff;
  for (const [op, network] of Object.entries(NETWORKS)) if (n === network) (all[op] ??= []).push({...file.find(n, number), op});
}
const bin = v => EDGES.findIndex((e, k) => v >= e && v < EDGES[k + 1]);
// power: of the spacing against 400 m, by which the distances are divided
function count(some, power, take = () => true) {
  const there = EDGES.map(() => 0), read = EDGES.map(() => 0), heard = EDGES.map(() => 0);
  for (const [, lat, lon, cells] of some) for (const op of Object.keys(NETWORKS)) {
    const best = new Map(), east = M * Math.cos(lat * Math.PI / 180), spacing = file.spacing(NETWORKS[op], lat, lon), wide = (spacing / 400) ** power;
    if (!take(spacing)) continue;
    for (const [o, , , id, db] of cells) if (o === op) best.set(id >> 8, Math.max(best.get(id >> 8) ?? -99, db));
    for (const s of all[op]) {
      const d2 = ((s.lat - lat) * M) ** 2 + ((s.lon - lon) * east) ** 2;
      if (d2 > 4e8) continue;
      const k = bin(Math.sqrt(d2 + (s.reach / 3) ** 2) / wide), db = best.get(s.number) ?? -99;
      if (k < 0) continue;
      there[k]++;
      if (db >= READ) read[k]++; else if (db >= HEARD) heard[k]++;
    }
  }
  return {there, read, heard};
}
const learn = places.filter(p => days.indexOf(p[0]) < 6), test = places.filter(p => days.indexOf(p[0]) >= 6), row = (v, digits = 4) => v.slice(0, -1).map(x => x === null ? "-" : x >= 1 ? "1" : x.toPrecision(digits > 2 ? 2 : digits)).join(", ");
const parts = [[0, 450, "under 450 m"], [450, 700, "450 to 700 m"], [700, 1e9, "beyond"]];
console.log("part of the stations at a distance (m) that is read, by how far the third nearest is\n" + "".padEnd(16) + EDGES.slice(1, -1).map(e => `${e}`.padStart(6)).join(""));
for (const [a, b, name] of parts) { const c = count(learn, 0, s => s >= a && s < b); console.log(name.padEnd(16) + c.there.slice(0, -2).map((n, k) => (n < 100 ? "-" : `${(100 * c.read[k] / n).toFixed(1)}`).padStart(6)).join("")); }
// How well does each power say what was read on the other days? Mean of the logarithm, the higher the better
for (const power of [0, 0.25, 0.5, 0.75, 1]) {
  const c = count(learn, power), rate = kind => c.there.map((n, k) => (c[kind][k] + 0.02) / (n + 1)), t = rate("read"), h = rate("heard"), curve = r => r.map(x => x / r[0]);
  let sum = 0, n = 0;
  for (const [a, b] of parts) { const d = count(test, power, s => s >= a && s < b); d.there.forEach((m, k) => { if (m) sum += d.read[k] * Math.log(t[k]) + (m - d.read[k]) * Math.log(1 - t[k]), n += d.read[k]; }); }
  console.log(`power ${power}: ${(sum / n).toFixed(4)} for each station read on the test days\n  read       ${row(curve(t))}\n  only heard ${row(h.map(x => x / Math.max(...h)))}`);
}
