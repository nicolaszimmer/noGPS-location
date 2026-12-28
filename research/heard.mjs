// SPDX-License-Identifier: AGPL-3.0-or-later
// What do cells give that were only heard, without their message? Measured with the server's own code, on what heard.py writes. The first six days are to learn from:
// how far away stations are heard, and which numbers this device has read itself; the other four are the test.
import {execFileSync} from "node:child_process";
import {existsSync, readFileSync} from "node:fs";
import {Numbers, estimate} from "../server/src/heard.js";
import {Stations, combine} from "../server/src/locate.js";

const at = name => ["own/", ""].map(own => new URL(`../cells/${own}${name}.bin.xz`, import.meta.url).pathname).find(existsSync);
const unpacked = name => { const b = execFileSync("python3", ["-c", "import lzma,sys; sys.stdout.buffer.write(lzma.open(sys.argv[1]).read())", at(name)], {maxBuffer: 2 ** 26});
  return b.buffer.slice(b.byteOffset, b.byteOffset + b.length); };
const stations = new Stations(unpacked("AT")), numbers = new Numbers(unpacked("AT-numbers")), places = JSON.parse(readFileSync(0)), days = [...new Set(places.map(p => p[0]))].sort();
const NETWORKS = {A: ["232-01"], B: ["232-05", "232-10"], C: ["232-03"]}, READ = -4, HEARD = -10, NEAR = 9000;       // dB; accuracy.py says why B has two
const found = new Map(), station = (op, n) => {
  if (!found.has(op + n)) found.set(op + n, NETWORKS[op].map(p => stations.find(p, n)).filter(Boolean).sort((a, b) => a.reach - b.reach)[0] ?? null);
  return found.get(op + n);
};
const metres = (s, lat, lon) => Math.hypot((s.lat - lat) * 111195, (s.lon - lon) * 111195 * Math.cos(lat * Math.PI / 180));
const own = new Map(), learn = places.filter(p => days.indexOf(p[0]) < 6), test = places.filter(p => days.indexOf(p[0]) >= 6);
for (const [, , , cells] of learn) for (const [op, khz, pci, id, db] of cells) if (db >= READ) own.set(`${khz} ${pci}`, (own.get(`${khz} ${pci}`) ?? new Set()).add(`${op} ${id >> 8}`));

function run(some, one, with_numbers) {
  const all = [], several = [];
  for (const [, lat, lon, every] of some) {
    const cells = every.filter(c => c[4] >= HEARD), top = cells.reduce((a, b) => b[4] > a[4] ? b : a, [0, 0, 0, 0, -99]), read = one ? [top].filter(c => c[4] >= READ) : cells.filter(c => c[4] >= READ);
    const known = [...new Set(read.map(c => station(c[0], c[3] >> 8)).filter(Boolean))], rest = cells.filter(c => !read.includes(c));
    if (!known.length) continue;
    const now = combine(known), near = list => [...new Set(list)].filter(s => s && metres(s, now.lat, now.lon) < NEAR);
    const heard = !with_numbers ? [] : rest.map(([op, khz, pci]) => {
      const mine = near([...own.get(`${khz} ${pci}`) ?? []].map(k => station(k[0], +k.slice(2))));
      return mine.length ? mine : near(NETWORKS[op].flatMap(p => numbers.of(p, pci)).map(n => station(op, n)));
    }).filter(l => l.length);
    const then = known.length > 1 || heard.length ? estimate(now, known, heard, [], (...at) => stations.spacing(...at)) : now, result = [metres(now, lat, lon), metres(then, lat, lon), then.radius];
    all.push(result);
    if (rest.length > 1) several.push(result);
  }
  const at = (list, k) => [0.5, 0.68, 0.9].map(p => `${Math.round(list.map(r => r[k]).sort((a, b) => a - b)[Math.floor(p * list.length)])}`.padStart(5)).join("");
  return [["all", all], ["2 or more only heard", several]].map(([name, l]) => `  ${name.padEnd(22)}${String(l.length).padStart(5)} places  ${at(l, 0)} m  ->${at(l, 1)} m   inside the circle ${Math.round(100 * l.filter(r => r[1] <= r[2]).length / l.length)} %`).join("\n");
}
console.log("50, 68 and 90 % of the positions are within; the stations alone (locate.py) -> with probabilities (heard.js)");
for (const [what, some] of [["the days to learn from", learn], ["the test days", test]]) for (const one of [false, true]) for (const numbered of [false, true])
  console.log(`${what}, ${one ? "only the strongest cell is read" : "all cells of -4 dB or more are read"}, ${numbered ? "with" : "without"} the numbers of the others\n${run(some, one, numbered)}`);
