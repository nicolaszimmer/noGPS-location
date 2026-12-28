// SPDX-License-Identifier: AGPL-3.0-or-later
// pi5scan/heard.py is the same calculation in Python
import assert from "node:assert/strict";
import {execFileSync} from "node:child_process";
import {readFileSync} from "node:fs";
import {test} from "node:test";
import {Numbers, at_rest, estimate, joined, linked, names} from "../src/heard.js";
import {Stations, combine, locate, locate_all} from "../src/locate.js";

const metres = (a, b) => Math.hypot(a.lat - b.lat, (a.lon - b.lon) * Math.cos(a.lat * Math.PI / 180)) * 111195;
const read = name => { const b = readFileSync(new URL(`../public/cells/${name}`, import.meta.url)); return b.buffer.slice(b.byteOffset, b.byteOffset + b.length); };

test("the Python program and the server find the same places", () => {
  const stations = new Stations(read("DE.bin")), numbers = new Numbers(read("DE-numbers.bin")), network = "262-01", cases = [];
  const of = pci => numbers.of(network, pci).map(n => stations.find(network, n)).filter(Boolean), all = of(5), away = (a, b) => Math.hypot(a.lat - b.lat, (a.lon - b.lon) * 0.64) * 111195;
  for (let k = 0; k < all.length; k += 10) {
    const near = pci => of(pci).filter(s => away(s, all[k]) < 9000), known = [all[k], ...near(17).slice(0, k % 3)];
    const others = [40, 90, 211, 350].slice(0, k / 10 % 5).map(near), timed = [...known.map(s => [true, [s]]), ...others.filter(l => l.length).map(l => [false, l])];
    // The times as they are some 300 m from there; one of the cells is off by the slip of a clock, and some would be from two carriers
    const at = ([read, l], n) => ({at: 4999 + away({lat: all[k].lat + 0.002, lon: all[k].lon + 0.003}, l[0]) / 299.8 + (n === 3 ? 12 : 0), read, stations: l}), split = k / 10 % 4 === 3 ? 2 : 9;
    cases.push([{lat: all[k].lat + 0.001, lon: all[k].lon}, known, others, [timed.slice(0, split).map(at), timed.slice(split).map(at)].filter(l => l.length > 1)]);
  }
  const theirs = JSON.parse(execFileSync("python3", ["-c", `
import json, sys
from types import SimpleNamespace as S
from pi5scan import heard, locate
numbers, stations = heard.load("262-01"), locate.load("262-01")
said = [heard.estimate(S(**a), [S(**s) for s in known], [[S(**s) for s in l] for l in others],
  [[(c["at"], c["read"], [S(**s) for s in c["stations"]]) for c in cells] for cells in timed], stations.spacing) for a, known, others, timed in json.load(sys.stdin)]
print(json.dumps([said, [numbers.of("262-01", p) for p in (0, 5, 503)], next(s for s in (stations.find("262-01", n) for n in numbers.of("262-01", 5)) if s).lat]))`],
  {cwd: new URL("../..", import.meta.url).pathname, input: JSON.stringify(cases), encoding: "utf8"}));
  assert.ok(cases.length > 9 && cases.filter(c => c[3].length).length > 5);
  cases.forEach((c, k) => {
    const ours = estimate(...c, (...at) => stations.spacing(...at)), [lat, lon, radius] = theirs[0][k];
    assert.ok(Math.abs(ours.lat - lat) < 1e-9 && Math.abs(ours.lon - lon) < 1e-9, `case ${k}`);
    assert.equal(ours.radius, radius);
  });
  assert.deepEqual(theirs[1], [0, 5, 503].map(p => numbers.of(network, p)));
  assert.equal(theirs[2], all[0].lat);
});

test("where stations stand less densely, one that is heard may be farther away", () => {
  const stations = new Stations(read("DE.bin")), places = [[52.5, 13.4], [48.1, 11.6], [51.3, 9.5], [53.9, 12.3], [47.6, 10.1], [40, 0]];
  const theirs = JSON.parse(execFileSync("python3", ["-c", 'import json, sys; from pi5scan import locate; s = locate.load("262-01"); print(json.dumps([[s.spacing(n, *p) for n in ("262-01", "262-03", "999-99")] for p in json.load(sys.stdin)]))'],
    {cwd: new URL("../..", import.meta.url).pathname, input: JSON.stringify(places), encoding: "utf8"}));
  places.forEach((p, k) => ["262-01", "262-03", "999-99"].forEach((n, i) => assert.ok(Math.abs(stations.spacing(n, ...p) - theirs[k][i]) < 1e-6, `${n} at ${p}`)));
  assert.ok(theirs[0][0] < 1000 && theirs[3][0] > 1500);
  assert.deepEqual(theirs.map(t => t[2]), places.map(() => 8000));
  // The third nearest of all, one by one
  const all = [], at = {lat: Math.floor(51.3 * 400 + 0.5) / 400, lon: Math.floor(9.5 * 260 + 0.5) / 260}, net = stations.networks.indexOf("262-01");
  for (let k = 0; k < stations.count; k++) if (stations.view.getUint32(512 + 8 * k + 4, true) >>> 26 === net) all.push(stations.place(k));
  const third = all.map(s => Math.hypot(s.lat - at.lat, (s.lon - at.lon) * Math.cos(at.lat * Math.PI / 180)) * 111195).sort((a, b) => a - b)[2];
  assert.ok(Math.abs(third - theirs[2][0]) < 1e-6);
  // Two stations read, 1 km apart, and the place in between: the circle is wider in the country
  const known = [0, 1000].map(m => ({network: "262-01", number: m, lat: 51 + m / 111195, lon: 10, reach: 430})), circle = metres => estimate({lat: 51.0045, lon: 10}, known, [], [], () => metres).radius;
  assert.ok(circle(400) < circle(1600) && circle(1600) < circle(6400), `${[400, 1600, 6400].map(circle)}`);
});

test("and join the same observations", () => {
  const c = (pci, more) => ({earfcn: 3050, pci, ...more}), read = {plmn: "262-01", cell_id: 257}, o = (seconds, ...cells) => ({start: 1, seconds, cells});
  const list = [o(0, c(1), c(2), c(3, {missing: true})), o(300, c(1, read), c(2), c(4)), o(600, c(1), c(5), c(6), c(7)), o(900, c(1), c(2, {unconfirmed: true})), o(1801, c(1), c(2, read)), o(1900, c(9)), o(2000, c(9, read)), o(2100)];
  const ours = list.map(one => joined(one, list));
  assert.deepEqual(ours[0], [c(1, read), c(2), c(4)]);
  const sorted = l => l.map(cells => [...cells].sort((a, b) => a.pci - b.pci));
  assert.deepEqual(sorted([ours[2], ours[3], ours[5], ours[7]]), [[c(1), c(5), c(6), c(7)], [c(1)], [c(9)], []]);
  const theirs = JSON.parse(execFileSync("python3", ["-c", "import json, sys; from pi5scan import heard; l = json.load(sys.stdin); print(json.dumps([heard.joined(o, l) for o in l]))"],
    {cwd: new URL("../..", import.meta.url).pathname, input: JSON.stringify(list), encoding: "utf8"}));
  assert.deepEqual(sorted(theirs), sorted(ours));
});

test("two cells that accompany one on the way do not make it one place", () => {
  // On foot: 1 and 2 are heard all along, the others for a few hundred metres
  const o = (seconds, ...cells) => ({start: 1, seconds, cells: cells.map(pci => ({earfcn: 3050, pci}))}), pcis = l => l.map(c => c.pci).sort((a, b) => a - b);
  const way = [o(0, 1, 2, 3, 4), o(60, 1, 2, 3, 4, 5), o(120, 1, 2, 5, 6), o(600, 1, 2, 7, 8), o(1200, 1, 2, 9, 10, 11), o(1500, 1, 2)], ours = way.map(one => joined(one, way));
  assert.deepEqual(pcis(ours[0]), [1, 2, 3, 4, 5]);
  assert.deepEqual(pcis(ours[3]), [1, 2, 7, 8]);       // 2 of 6 with each of the others, and the last one is a part of it
  assert.deepEqual(pcis(ours[4]), [1, 2, 9, 10, 11]);  // 2 of 5 with the last one: just enough
  const theirs = JSON.parse(execFileSync("python3", ["-c", "import json, sys; from pi5scan import heard; l = json.load(sys.stdin); print(json.dumps([heard.joined(o, l) for o in l]))"],
    {cwd: new URL("../..", import.meta.url).pathname, input: JSON.stringify(way), encoding: "utf8"}));
  assert.deepEqual(theirs.map(pcis), ours.map(pcis));
});

test("the times of one place are laid on top of each other", () => {
  const c = (earfcn, pci, after_us, more) => ({earfcn, pci, after_us, ...more}), o = (seconds, ...cells) => ({start: 1, seconds, cells}), times = l => Object.fromEntries(l.filter(x => x.after_us !== undefined).map(x => [`${x.earfcn} ${x.pci}`, x.after_us]));
  const list = [o(0, c(3050, 1, 4999), c(3050, 2, 1), c(2850, 9, 700)), o(300, c(3050, 1, 100.2), c(3050, 2, 102.1), c(3050, 3, 98.2)), o(600, c(3050, 1, 3000), c(3050, 2, 3014)), o(900, c(3050, 7, 5), c(3050, 1, 2, {missing: true}), c(2850, 9, 3))];
  const ours = list.map(one => joined(one, list)), relative = l => { const t = times(l), zero = t["3050 1"]; return Object.fromEntries(Object.entries(t).map(([k, v]) => [k, v - zero])); };
  // The clock has slipped by 12 us once: the middle of three does not care. The other carrier has one cell only, and 7 was never heard with one of the others
  assert.deepEqual(relative(ours[0]), {"3050 1": 0, "3050 2": 2, "3050 3": -2});
  assert.deepEqual(times(ours[3]), {});
  assert.deepEqual(times(joined(o(0, c(3050, 1, 5), c(3050, 2, 6.3, {unconfirmed: true})), [])), {});
  const theirs = JSON.parse(execFileSync("python3", ["-c", "import json, sys; from pi5scan import heard; l = json.load(sys.stdin); print(json.dumps([heard.joined(o, l) for o in l]))"],
    {cwd: new URL("../..", import.meta.url).pathname, input: JSON.stringify(list), encoding: "utf8"}));
  assert.deepEqual(theirs.map(times), ours.map(times));
});

test("times narrow the position down, and do no harm if the stations are not in step", () => {
  const M = 111195, east = M * Math.cos(48.2 * Math.PI / 180), at = (x, y) => ({lat: 48.2 + y / M, lon: 16.4 + x / east, reach: 430}), stations = [at(-700, 0), at(800, 100), at(0, 900)], sums = {without: 0, exact: 0, one: 0};
  const third = p => Math.max(...stations.map(s => metres(s, p)));       // there are no others
  for (const me of [[250, 200], [0, 0], [-300, 400], [500, 500], [100, -300]]) {
    const way = s => Math.hypot((s.lon - 16.4) * east - me[0], (s.lat - 48.2) * M - me[1]) / 299.8, off = p => Math.hypot((p.lon - 16.4) * east - me[0], (p.lat - 48.2) * M - me[1]);
    const go = clocks => estimate(at(0, 300), stations, [], clocks ? [stations.map((s, k) => ({at: 1000 + clocks[k] + way(s), read: true, stations: [s]}))] : [], (network, lat, lon) => third({lat, lon}));
    const without = go(null), exact = go([0, 0, 0]), apart = go([0, 1700, 3100]);
    assert.ok(off(exact) < off(without) / 2, `${me}: ${off(exact)} m, without times ${off(without)} m`);
    assert.ok(exact.radius < without.radius);
    assert.ok(Math.hypot((apart.lat - without.lat) * M, (apart.lon - without.lon) * east) < 1, "not in step: as without");
    // One of the three is not in step, or its clock has slipped: what the other two tell is right, though a curve only
    for (const clocks of [[40, 0, 0], [0, 40, 0], [0, 0, 40]]) sums.one += off(go(clocks)) / 3;
    sums.without += off(without), sums.exact += off(exact);
  }
  assert.ok(sums.one < sums.without, `${sums.one / 5} m, without times ${sums.without / 5} m`);
});

// A way of 4 km due east, a step of 100 m and a minute each time, past made-up stations 350 m to the left and right of it; the times say how far each is
const START = {lat: 50, lon: 10}, along = m => ({lat: START.lat, lon: START.lon + m / 111195 / Math.cos(START.lat * Math.PI / 180)});
const masts = Array.from({length: 9}, (_, k) => ({network: "262-01", number: 1000 + k, lat: START.lat + (k % 2 ? 350 : -350) / 111195, lon: along(500 * k).lon, reach: 430}));
const walk = Array.from({length: 40}, (_, n) => {
  const here = along(100 * n), near = masts.map((s, k) => [s, k, metres(s, here)]).filter(x => x[2] < 900);
  return {start: 1, seconds: 60 * n, here, cells: near.map(([s, k, d]) => ({earfcn: 3050, pci: k, after_us: 100 + d / 299.8, ...((n + k) % 4 && {plmn: s.network, tac: 1, cell_id: s.number * 256})}))};
});
const file = {find: (network, number) => masts.find(s => s.number === number) ?? null}, numbered = async (c, near) => masts.filter((s, k) => k === c.pci && near(s));
const prepared = list => list.map(o => {
  const known = o.cells.filter(c => c.plmn).map(c => masts[c.pci]), heard = o.cells.filter(c => !c.plmn).map(c => [masts[c.pci]].filter(Boolean));
  return {...o, names: names(o.cells), around: combine(known), known, heard, timed: o.cells.length > 1 && o.cells.every(c => c.after_us !== undefined) ? [o.cells.map(c => ({at: c.after_us, read: !!c.plmn, stations: [masts[c.pci]]}))] : []};
});

test("on the way each place is found, and it does not hang back", async () => {
  assert.ok(walk.slice(5, 35).every(o => !at_rest(o, walk)));
  const places = await locate_all(walk, async () => file, null, numbered), middle = v => [...v].sort((a, b) => a - b)[v.length >> 1], off = list => list.map((p, n) => metres(p, walk[n].here));
  const now = off(places), inside = now.slice(4, 36), ahead = places.map((p, n) => (p.lon - walk[n].here.lon) * 111195 * Math.cos(START.lat * Math.PI / 180)).slice(4, 36);
  assert.ok(Math.max(...inside) < 150 && middle(inside) < 60, `${inside.map(Math.round)}`);
  assert.ok(Math.abs(ahead.reduce((a, b) => a + b) / ahead.length) < 30);
  // At both ends there are stations on one side only, and it is drawn there: that is not solved
  assert.ok(Math.max(...now) < 450);
  // All cells of the half hour at the same place together, as at rest, would put it farther off
  assert.ok(middle(off(await Promise.all(walk.map(o => locate(joined(o, walk), async () => file, null, numbered))))) > 3 * middle(now));
  assert.ok(places.filter((p, n) => now[n] <= p.radius).length > 35);
});

test("one that rests is not taken for one on the way", async () => {
  // Three cells all the time, others come and go
  const o = n => ({start: 1, seconds: 300 * n, cells: [0, 1, 2, 3 + n % 3, 6 + n % 2].map(pci => ({earfcn: 3050, pci}))}), night = Array.from({length: 20}, (_, n) => o(n));
  assert.ok(night.every(one => at_rest(one, night)));
  assert.ok(at_rest(walk[0], []));
  assert.ok(!at_rest(walk[20], walk));
});

test("the Python program links as the server does", () => {
  // With a jump of many kilometres, one that heard nothing it could read, and a pause
  const list = prepared([...walk.slice(0, 6), {start: 1, seconds: 400, cells: [{earfcn: 3050, pci: 1}, {earfcn: 3050, pci: 2}]}, {start: 1, seconds: 420, cells: [{earfcn: 2850, pci: 77}]}, ...walk.slice(9, 12), ...walk.slice(30, 33).map(o => ({...o, seconds: o.seconds - 900}))]);
  const ours = linked(list), theirs = JSON.parse(execFileSync("python3", ["-c", `
import json, sys
from types import SimpleNamespace as S
from pi5scan import heard
s = lambda l: [S(**x) for x in l]
some = [{**o, "around": o["around"] and S(**o["around"]), "known": s(o["known"]), "heard": [s(l) for l in o["heard"]], "timed": [[(c["at"], c["read"], s(c["stations"])) for c in l] for l in o["timed"]]} for o in json.load(sys.stdin)]
print(json.dumps(heard.linked(some)))`], {cwd: new URL("../..", import.meta.url).pathname, input: JSON.stringify(list.map(({names, ...o}) => o)), encoding: "utf8"}));
  assert.equal(ours[7], null);
  assert.equal(theirs[7], null);
  ours.forEach((p, k) => { if (p) assert.ok(Math.abs(p.lat - theirs[k][0]) < 1e-8 && Math.abs(p.lon - theirs[k][1]) < 1e-8 && Math.abs(p.radius - theirs[k][2]) <= 10, `${k}`); });
  assert.ok(ours.filter(Boolean).length === list.length - 1);
});

test("a long way is linked in pieces, and one hardly sees it", () => {
  const there = [...walk, ...[...walk].reverse()], list = prepared(Array.from({length: 300}, (_, n) => ({...there[n % 80], seconds: 60 * n}))), all = linked(list), part = linked(list.slice(75, 225));
  assert.equal(all.length, 300);
  // The cells of the map begin elsewhere in each piece: that makes up to half of one, 75 m
  for (let k = 100; k < 200; k++) assert.ok(metres(all[k], part[k - 75]) < 75, `${k}: ${metres(all[k], part[k - 75])}`);
});
