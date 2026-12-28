// SPDX-License-Identifier: AGPL-3.0-or-later
// The whole server in Cloudflare's own runtime, on this computer. No account needed.
import assert from "node:assert/strict";
import {execFileSync, spawn} from "node:child_process";
import {createHash} from "node:crypto";
import {createServer} from "node:http";
import {mkdtempSync, readFileSync, rmSync} from "node:fs";
import {tmpdir} from "node:os";
import {after, before, test} from "node:test";
import {Numbers, estimate} from "../src/heard.js";
import {Stations, combine} from "../src/locate.js";

const here = new URL("..", import.meta.url).pathname, state = mkdtempSync(`${tmpdir()}/cell-map-`), port = 8790 + process.pid % 200, base = `http://127.0.0.1:${port}`;
const VIEW = "a password for the tests only", KEY = "k".repeat(43), env = {...process.env, CI: "1", WRANGLER_SEND_METRICS: "false", NO_COLOR: "1"};
const wrangler = (...args) => execFileSync("npx", ["wrangler", ...args], {cwd: here, env, stdio: "pipe"});
const sql = text => wrangler("d1", "execute", "cell-map", "--local", "--persist-to", state, "--command", text);
let server, cookie;

// Instead of beaconDB: what it was asked, and what it knows
const asked = [], known = new Map();
const beacondb = createServer(async (request, answer) => {
  let body = "";
  for await (const part of request) body += part;
  asked.push({body: JSON.parse(body), agent: request.headers["user-agent"], all: JSON.stringify(request.headers)});
  const [status, said] = known.get(JSON.parse(body).cellTowers[0].cellId) ?? [404, {error: {code: 404}}];
  answer.writeHead(status, {"content-type": "application/json"}).end(JSON.stringify(said));
});

before(async () => {
  await new Promise(r => beacondb.listen(0, "127.0.0.1", r));
  wrangler("d1", "execute", "cell-map", "--local", "--persist-to", state, "--file", "schema.sql");
  sql(`INSERT INTO devices VALUES ('bicycle', '${createHash("sha256").update(KEY).digest("hex")}'), ('other', '${"0".repeat(64)}')`);
  server = spawn("npx", ["wrangler", "dev", "--local", "--port", port, "--persist-to", state, "--test-scheduled", "--var", `VIEW_KEY:${VIEW}`, "--var", `BEACONDB:http://127.0.0.1:${beacondb.address().port}/v1/geolocate`], {cwd: here, env, stdio: "ignore", detached: true});
  for (let k = 0; k < 150; k++) {
    if (await fetch(`${base}/login`).then(r => r.ok, () => false)) return;
    await new Promise(r => setTimeout(r, 200));
  }
  throw new Error("the server does not start");
}, {timeout: 60000});
after(() => { beacondb.close(); try { process.kill(-server.pid); } catch { /* gone already */ } rmSync(state, {recursive: true, force: true}); });

const send = (body, key = KEY) => fetch(`${base}/api/observations`, {method: "POST", headers: key ? {authorization: `Bearer ${key}`} : {}, body: typeof body === "string" ? body : JSON.stringify(body)});
const look = (path, options = {}) => fetch(base + path, {redirect: "manual", ...options, headers: {cookie, ...options.headers}});
const log_in = password => fetch(`${base}/login`, {method: "POST", redirect: "manual", body: new URLSearchParams({password})});
const NOW = Math.floor(Date.now() / 1000), file = readFileSync(`${here}public/cells/DE.bin`), germany = new Stations(file.buffer.slice(file.byteOffset, file.byteOffset + file.length));
const station = k => { const v = germany.view.getUint32(512 + 8 * k + 4, true) >>> 6; return {plmn: germany.networks[v >>> 20], number: v & 0xfffff}; };
const cell = (k, more = {}) => ({earfcn: 3050, pci: 397, snr: -1.5, plmn: station(k).plmn, tac: 1, cell_id: station(k).number * 256 + 3, ...more});

test("nothing without the password", async () => {
  cookie = "";
  for (const path of ["/", "/map.js", "/index.html", "/stays.js", "/vendor/leaflet.js"]) assert.equal((await look(path)).headers.get("location"), "/login" && `${base}/login`, path);
  for (const path of ["/api/devices", "/api/track?device=bicycle&from=0&to=9999999999"]) assert.equal((await look(path)).status, 401);
  assert.equal((await look("/api/track?device=bicycle", {method: "DELETE"})).status, 401);
  assert.equal((await look("/cells/DE.bin")).status, 404);
  assert.match((await log_in("wrong")).headers.get("location"), /\/login\?wrong$/);
  const r = await log_in(VIEW), set = r.headers.get("set-cookie");
  assert.match(set, /^__Host-map=\d+\.[0-9a-f]{64}; .*Secure; HttpOnly; SameSite=Strict$/);
  cookie = set.split(";")[0];
  assert.equal((await look("/api/devices")).status, 200);
  const page = await look("/");
  assert.equal(page.status, 200);
  assert.match(page.headers.get("content-security-policy"), /default-src 'self'/);
  const [until, signature] = cookie.split("=")[1].split(".");
  for (const bad of [`${+until + 1}.${signature}`, `${until}.${"0".repeat(64)}`, `1.${signature}`]) assert.equal((await look("/api/devices", {headers: {cookie: `__Host-map=${bad}`}})).status, 401);
});

test("only a device with its key may send", async () => {
  const some = {observations: [{start: 1, seconds: 5, timestamp: NOW, cells: []}]};
  assert.equal((await send(some, "")).status, 401);
  assert.equal((await send(some, "x".repeat(43))).status, 401);
  for (const bad of ["{", {}, {observations: [{start: 1, seconds: 5}]}, {observations: [{start: 1, seconds: 5, cells: [{earfcn: 1, pci: 504}]}]}, {observations: Array(5001).fill(some.observations[0])}])
    assert.equal((await send(bad)).status, 400);
});

test("a log becomes a track", async () => {
  const at = NOW - 86400, k = 50000, s = germany.find(station(k).plmn, station(k).number), body = {device: "somebody else", observations: [
    {start: 1, seconds: 15, timestamp: at, timestamp_latest: at + 90, battery_mv: 3904, battery_ma: -85.3, cells: [cell(k), {earfcn: 2900, pci: 5, snr: -9}, {earfcn: 3050, pci: 7, missing: true}]},
    {start: 1, seconds: 315, timestamp: at + 300, timestamp_latest: at + 390, cells: [{earfcn: 3050, pci: 5, snr: -9, plmn: "<b>", cell_id: 5}]},
    {start: 2, seconds: 15, timestamp: null, timestamp_latest: at + 900, cells: [cell(k, {cell_id: 2 ** 28 - 1})]},
    {start: 2, seconds: 99, timestamp: null, timestamp_latest: null, cells: []}]};
  for (let twice = 0; twice < 2; twice++) assert.deepEqual(await (await send(body)).json(), {device: "bicycle", stored: 3, without_time: 1});
  const [a, b, c, ...none] = await (await look(`/api/track?device=bicycle&from=${at - 5}&to=${at + 5000}`)).json();
  assert.deepEqual(none, []);
  assert.ok(Math.abs(a.lat - s.lat) < 1e-9 && Math.abs(a.lon - s.lon) < 1e-9);
  assert.deepEqual([a.at, a.at_latest, a.radius, a.stations, a.unknown, a.battery_mv, a.battery_ma], [at, at + 90, s.reach, 1, 0, 3904, -85.3]);
  assert.deepEqual(a.cells[2], {earfcn: 3050, pci: 7, missing: true});
  assert.deepEqual([b.lat, b.cells], [null, [{earfcn: 3050, pci: 5, snr: -9}]]);
  assert.deepEqual([c.lat, c.unknown, c.at], [null, 1, at + 900]);
  assert.deepEqual((await (await look("/api/devices")).json()).devices.map(d => [d.name, d.observations, d.last]), [["bicycle", 3, at + 900], ["other", 0, null]]);
});

const numbers_file = readFileSync(`${here}public/cells/DE-numbers.bin`), numbers = new Numbers(numbers_file.buffer.slice(numbers_file.byteOffset, numbers_file.byteOffset + numbers_file.length));
const away = (a, b) => Math.hypot((a.lat - b.lat) * 111195, (a.lon - b.lon) * 111195 * Math.cos(a.lat * Math.PI / 180));

test("the file of numbers", () => {
  let all = 0, placed = 0;
  for (const network of numbers.networks) for (let pci = 0; pci < 504; pci += 7) {
    const list = numbers.of(network, pci);
    all += list.length;
    assert.deepEqual(list, [...new Set(list)].sort((a, b) => a - b));
    placed += list.filter(n => germany.find(network, n)).length;
  }
  assert.ok(all > 40000 && placed > 0.99 * all);
  assert.deepEqual(numbers.of("999-99", 5), []);
  assert.throws(() => new Numbers(new ArrayBuffer(600)));
});

test("a cell that was only heard narrows the position down, and nothing more", async () => {
  const at = NOW - 30000, seen = async (n, ...cells) => {
    await send({observations: [{start: 50 + n, seconds: 1, timestamp: at + n, cells}]});
    return (await (await look(`/api/track?device=bicycle&from=${at + n}&to=${at + n + 1}`)).json())[0];
  };
  // Two stations of one network, 400 to 900 m apart; and a number that only the other one has there
  let a, b, pci;
  for (let k = 60000; !b; k++) {
    a = germany.find(station(k).plmn, station(k).number);
    if (a.reach > 720 || !numbers.networks.includes(a.network)) continue;
    for (pci = 0; pci < 504 && !b; pci++) {
      const near = numbers.of(a.network, pci).map(n => germany.find(a.network, n)).filter(s => s && away(a, s) < 9000);
      if (near.length === 1 && near[0].reach < 1200 && away(a, near[0]) > 400 && away(a, near[0]) < 900) b = near[0];
    }
  }
  pci--;
  const of = (s, more) => ({earfcn: 3300, pci: 9, plmn: s.network, tac: 1, cell_id: s.number * 256 + 1, ...more}), only = {earfcn: 3300, pci, snr: -11};
  // Nothing has been read on this carrier yet: whose cell this is, is not guessed
  let p = await seen(1, of(a, {earfcn: 3100}), only);
  assert.ok(away(p, a) < 1);
  assert.equal(p.radius, a.reach);
  // Now it is known who sends there. The file has the number
  p = await seen(2, of(a), only);
  // Against the one read alone: that is not quite at its station, as it may be heard farther where they stand less densely
  const alone = estimate(a, [a], [], [], (...where) => germany.spacing(...where));
  assert.ok(away(p, b) < away(alone, b) - 30 && away(p, a) < away(a, b), `${away(p, a)} m from the one, ${away(p, b)} m from the other, ${away(alone, b)} m without it`);
  assert.deepEqual([p.stations, p.unknown, p.cells[1]], [1, 0, only], "it stays a cell without a name");
  assert.ok(away(await seen(3, of(a), {...only, unconfirmed: true}), a) < 1, "not if the number is not sure");
  assert.ok(away(await seen(4, of(a), {...only, missing: true}), a) < 1);
  // A number that this device has read itself counts more than the file
  const c = [...Array(40)].map((_, k) => germany.find(station(60000 + 37 * k).plmn, station(60000 + 37 * k).number)).find(s => away(a, s) > 9000);
  let d;
  for (let k = 0; !d; k++) { const s = germany.find(station(k).plmn, station(k).number); if (s.network === a.network && s.reach < 1200 && away(a, s) > 400 && away(a, s) < 900 && s.number !== b.number) d = s; }
  await seen(5, of(d, {pci}));
  const q = await seen(6, of(a), only);
  assert.ok(away(q, d) < away(p, d), "it is drawn to the one read before");
  await seen(7, of(c, {pci: 8}));
  assert.ok(away(await seen(8, of(a), {earfcn: 3300, pci: 8, snr: -11}), c) > 9000 - 6000, "but not to one that is far away");
  // Two that were read: between them
  const both = await seen(9, of(a), of(d, {pci})), old = combine([a, d]);
  assert.ok(both.stations === 2 && away(both, old) < 1000);
});

test("at one place each observation also gets the cells of those around it", async () => {
  // A station near, and one 1 to 3 km away; the Pico hears both all the time, but reads now this one, now that one
  let near, far;
  for (let k = 70000; !far; k++) {
    near = germany.find(station(k).plmn, station(k).number);
    for (let j = 0; near.reach < 500 && !far && j < germany.count; j += 7) { const s = germany.find(station(j).plmn, station(j).number); if (s.network === near.network && s.reach < 500 && away(s, near) > 1000 && away(s, near) < 3000) far = s; }
  }
  const at = NOW - 20000, unread = {earfcn: 3100, pci: 100}, unread2 = {earfcn: 3100, pci: 200}, read = (s, pci) => ({earfcn: 3100, pci, plmn: s.network, tac: 1, cell_id: s.number * 256 + 1});
  const o = (seconds, cells, start = 90) => ({start, seconds, timestamp: at + seconds, cells}), track = async () => (await (await look(`/api/track?device=bicycle&from=${at}&to=${at + 9000}`)).json());
  await send({observations: [o(0, [read(near, 100), unread2]), o(300, [unread, read(far, 200)]), o(600, [read(near, 100), unread2]), o(4000, [unread, read(far, 200)]), o(4300, [{earfcn: 3100, pci: 7}])]});
  const [a, b, c, late, other] = await track();
  assert.deepEqual([a.stations, b.stations, c.stations, late.stations], [2, 2, 2, 1]);
  assert.ok(away(a, b) < 1 && away(b, c) < 1, "no jump");
  assert.ok(away(late, far) < away(near, far) / 2, "too late to be of help");
  assert.deepEqual(late.cells, [unread, read(far, 200)], "what was heard stays as it was");
  assert.equal(other.lat, null, "another place");
  // What comes later helps what is stored already, and the other way round
  await send({observations: [o(5000, [read(near, 100), unread2])]});
  const again = await track();
  assert.deepEqual([again[3].stations, again[5].stations], [2, 2]);
  assert.ok(away(again[3], again[5]) < 1 && away(again[3], b) < 1);
  assert.deepEqual(again.slice(0, 3), [a, b, c]);
  // Another start of the Pico may be anywhere
  await send({observations: [o(5100, [unread, read(far, 200)], 91)]});
  assert.equal((await track()).at(-1).stations, 1);
});

test("beaconDB is asked for what is missing here, once, and for nothing else", async () => {
  const lost = (sector, more = {}) => ({earfcn: 3050, pci: sector, snr: 3, plmn: "262-01", tac: 77, cell_id: 1048570 * 256 + sector, ...more}), at = NOW - 40000;
  let start = 100;
  const seen = async (...cells) => {
    asked.length = 0;
    await send({observations: [{start: ++start, seconds: 1, timestamp: at + start, cells}]});
    const [o] = await (await look(`/api/track?device=bicycle&from=${at + start}&to=${at + start + 1}`)).json();
    return {asked: asked.map(a => a.body.cellTowers[0].cellId % 256), at: o.lat === null ? null : [o.lat, o.lon], radius: o.radius, stations: o.stations, unknown: o.unknown};
  };
  const nowhere = {at: null, radius: null}, here = {location: {lat: 50.5, lng: 8.25}, accuracy: 50};
  known.set(lost(1).cell_id, [200, here]);
  assert.deepEqual(await seen(lost(1)), {asked: [1], at: [50.5, 8.25], radius: 2500, stations: 1, unknown: 0});
  assert.deepEqual(await seen(lost(1)), {asked: [], at: [50.5, 8.25], radius: 2500, stations: 1, unknown: 0}, "kept");
  assert.deepEqual(await seen(lost(2)), {asked: [2], ...nowhere, stations: 0, unknown: 1});
  assert.deepEqual(await seen(lost(2), lost(1)), {asked: [], at: [50.5, 8.25], radius: 2500, stations: 1, unknown: 0}, "another sector of the same station");
  assert.deepEqual((await seen(cell(50000))).asked, [], "known here");
  assert.deepEqual(await seen(lost(3, {tac: undefined}), lost(3, {plmn: undefined}), lost(3, {missing: true})), {asked: [], ...nowhere, stations: 0, unknown: 1}, "not without its area");
  known.set(lost(4).cell_id, [200, {...here, accuracy: 5000}]).set(lost(5).cell_id, [200, {...here, accuracy: 300000}]);
  assert.equal((await seen(lost(4))).radius, 5000);
  assert.deepEqual(await seen(lost(5)), {asked: [5], ...nowhere, stations: 0, unknown: 1}, "reported from all over the country");
  for (const bad of [[500, {}], [200, {}], [200, {location: {lat: 95, lng: 0}, accuracy: 1}], [429, {}]]) {
    known.set(lost(6).cell_id, bad);
    assert.deepEqual(await seen(lost(6)), {asked: [6], ...nowhere, stations: 0, unknown: 1}, "no answer is not kept");
  }
  known.set(lost(6).cell_id, [500, {}]);
  assert.deepEqual((await seen(lost(6), lost(7))).asked, [6], "and it is left alone then");
  known.delete(lost(6).cell_id);
  assert.equal((await seen(...Array.from({length: 40}, (_, k) => lost(100 + k)))).asked.length, 20, "not too many at once");
  await seen(lost(99));
  assert.deepEqual(asked[0].body, {considerIp: false, cellTowers: [{radioType: "lte", mobileCountryCode: 262, mobileNetworkCode: 1, locationAreaCode: 77, cellId: lost(99).cell_id}]});
  assert.equal(asked[0].agent, "lte-cell-lookup/1.0");
  assert.doesNotMatch(asked[0].all + JSON.stringify(asked[0].body), /bicycle|kkkk/);
  assert.equal((await (await look("/api/devices")).json()).beacondb, true);
});

test("what is old goes, and all of it if somebody asks", async () => {
  const old = NOW - 91 * 86400;
  await send({observations: [{start: 9, seconds: 1, timestamp: old, timestamp_latest: old, cells: []}, {start: 9, seconds: 2, timestamp: old, timestamp_latest: NOW - 5, cells: []}]});
  const count = async () => (await (await look(`/api/track?device=bicycle&from=${old - 5}&to=${old + 5}`)).json()).length;
  assert.equal(await count(), 2);
  assert.equal((await fetch(`${base}/__scheduled?cron=17+3+*+*+*`)).status, 200);
  assert.equal(await count(), 1);
  assert.ok((await (await look("/api/track?device=bicycle", {method: "DELETE"})).json()).deleted >= 1);
  assert.equal((await (await look("/api/devices")).json()).devices[0].observations, 0);
  assert.match(String(wrangler("d1", "execute", "cell-map", "--local", "--persist-to", state, "--json", "--command", "SELECT COUNT(*) AS n FROM numbers")), /"n": 0/);
  asked.length = 0;
  await send({observations: [{start: 300, seconds: 1, timestamp: NOW - 50, cells: [{earfcn: 3050, pci: 1, plmn: "262-01", tac: 77, cell_id: 1048570 * 256 + 1}]}]});
  assert.equal(asked.length, 1, "nor is anything left of what beaconDB said");
});
