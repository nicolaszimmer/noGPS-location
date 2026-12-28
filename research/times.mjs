// SPDX-License-Identifier: AGPL-3.0-or-later
// Do the times of the cells make the positions better? Measured with the server's own code, on what times.py writes: places, cells and the errors of the stations' places are
// real, the times are computed from the real distances, with detours as measured by phones and with the Pico's own errors.
import {execFileSync} from "node:child_process";
import {existsSync, readFileSync} from "node:fs";
import {Numbers, joined} from "../server/src/heard.js";
import {Stations, locate} from "../server/src/locate.js";

const at = name => ["own/", ""].map(own => new URL(`../cells/${own}${name}.bin.xz`, import.meta.url).pathname).find(existsSync);
const unpacked = name => { const b = execFileSync("python3", ["-c", "import lzma,sys; sys.stdout.buffer.write(lzma.open(sys.argv[1]).read())", at(name)], {maxBuffer: 2 ** 26});
  return b.buffer.slice(b.byteOffset, b.byteOffset + b.length); };
const stations = new Stations(unpacked("AT")), numbers = new Numbers(unpacked("AT-numbers")), {places, stands, detours} = JSON.parse(readFileSync(process.argv[2]));
const NETWORKS = {A: "232-01", B: "232-05", C: "232-03"}, READ = -4, HEARD = -10, US = 299.8;
const metres = (a, b) => Math.hypot((a.lat - b.lat) * 111195, (a.lon - b.lon) * 111195 * Math.cos(a.lat * Math.PI / 180));
const own = new Map();
for (const [, , , cells] of places) for (const [op, khz] of cells) own.set(khz, NETWORKS[op]);
const near = async (c, close) => numbers.of(own.get(c.khz), c.pci).map(n => stations.find(own.get(c.khz), n)).filter(s => s && close(s));

let seed = 7;
const random = () => (seed = (seed * 1103515245 + 12345) % 2147483648) / 2147483648, bell = () => Math.sqrt(-2 * Math.log(random() + 1e-12)) * Math.cos(2 * Math.PI * random());
// us. own: how exactly the Pico measures; step: what it rounds to; slips: how often its clock slips by up to 20 us; clocks: how far the stations' clocks are apart
const kinds = {
  "without the times": null,
  "rounded to 1 us, as the Pico did at first": {own: 0.3, step: 0.98, slips: 0.12, clocks: 0.2},
  "as it does now": {own: 0.2, step: 0.1, slips: 0.12, clocks: 0.2},
  "if the stations were not in step at all": {own: 0.2, step: 0.1, slips: 0.12, clocks: Infinity},
  "if they were 3 us apart": {own: 0.2, step: 0.1, slips: 0.12, clocks: 3},
};
for (const several of [2, 3]) {
  console.log(`Places where ${several === 2 ? "two" : "three or more"} stations are heard on one carrier:`);
  for (const [name, kind] of Object.entries(kinds)) {
    const clocks = new Map(), off = [], k = kind ?? kinds["as it does now"];
    let inside = 0;
    seed = 7;
    for (const [, lat, lon, every] of places) {
      const seen = new Map(), cells = every.filter(c => c[4] >= HEARD).map(([op, khz, pci, id, db]) => {
        const c = {earfcn: khz, khz, pci, ...(db >= READ ? {plmn: NETWORKS[op], cell_id: id} : {})}, station = id >> 8;
        if (!stands[id]) return c;
        if (!clocks.has(station)) clocks.set(station, k.clocks === Infinity ? 5000 * random() : k.clocks * bell());
        const way = (metres({lat, lon}, {lat: stands[id][0], lon: stands[id][1]}) + detours[Math.floor(detours.length * random())]) / US;
        const t = 1000 + way + clocks.get(station) + k.own * bell() + (random() < k.slips ? 40 * (random() - 0.5) : 0);
        seen.set(khz, (seen.get(khz) ?? new Set()).add(station));
        return {...c, after_us: ((Math.round(t / k.step) * k.step) % 5000 + 5000) % 5000};
      });
      const most = Math.max(0, ...[...seen.values()].map(s => s.size));
      if (several === 2 ? most !== 2 : most < 3) continue;
      const p = await locate(kind ? joined({seconds: 0, cells}, []) : cells.map(({after_us, ...c}) => c), () => stations, null, near);
      if (p.lat === null) continue;
      off.push(metres(p, {lat, lon})), inside += off.at(-1) <= p.radius;
    }
    off.sort((a, b) => a - b);
    const within = part => String(Math.round(off[Math.floor(part * off.length)])).padStart(5);
    console.log(`  ${name.padEnd(44)}${String(off.length).padStart(5)}   50/68/90 %: ${within(0.5)}${within(0.68)}${within(0.9)} m   mean ${Math.round(off.reduce((a, b) => a + b, 0) / off.length)} m   in the circle ${Math.round(100 * inside / off.length)} %`);
  }
}
