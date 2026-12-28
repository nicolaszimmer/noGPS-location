// SPDX-License-Identifier: AGPL-3.0-or-later
// A Pico's log on a map. It is a record of where somebody has been: nothing here can be read without the password, and what is older than KEEP_DAYS goes.
import {NEARBY_S, Numbers} from "./heard.js";
import {COUNTRIES, Stations, ask_beacondb, locate_all} from "./locate.js";

const LARGEST = 2_000_000, MOST = 5000, SESSION_S = 30 * 86400, COOKIE = "__Host-map";
const json = (body, status = 200, headers = {}) => Response.json(body, {status, headers: {"cache-control": "no-store", ...headers}});
const wrong = (status, what) => json({error: what}, status);
const bytes = text => new TextEncoder().encode(text), hex = buffer => [...new Uint8Array(buffer)].map(b => b.toString(16).padStart(2, "0")).join("");
const now = () => Math.floor(Date.now() / 1000);

export const hash = async text => hex(await crypto.subtle.digest("SHA-256", bytes(text)));

// Both to the same length first: how long the comparison takes tells nothing
async function same(a, b) {
  const [x, y] = await Promise.all([a, b].map(t => crypto.subtle.digest("SHA-256", bytes(t))));
  return crypto.subtle.timingSafeEqual(x, y);
}

async function sign(env, text) {
  const key = await crypto.subtle.importKey("raw", bytes(env.VIEW_KEY), {name: "HMAC", hash: "SHA-256"}, false, ["sign"]);
  return hex(await crypto.subtle.sign("HMAC", key, bytes(text)));
}

async function may_look(request, env) {
  const [until, signature] = (request.headers.get("cookie") ?? "").match(/(?:^|; )__Host-map=(\d+)\.([0-9a-f]{64})/)?.slice(1) ?? [];
  return !!until && +until > now() && await same(signature, await sign(env, until));
}

async function log_in(request, env) {
  const given = (await request.formData()).get("password");
  if (typeof given !== "string" || !await same(given, env.VIEW_KEY)) return Response.redirect(new URL("/login?wrong", request.url), 303);
  const until = String(now() + SESSION_S);
  return new Response(null, {status: 303, headers: {location: "/", "set-cookie": `${COOKIE}=${until}.${await sign(env, until)}; Max-Age=${SESSION_S}; Path=/; Secure; HttpOnly; SameSite=Strict`}});
}

const files = new Map();        // a country's stations, as long as this worker lives
function loader(env, origin, Kind, ending) {
  return country => {
    const name = `${country}${ending}`;
    if (!files.has(name)) {
      const file = env.ASSETS.fetch(new URL(`/cells/${name}`, origin)).then(async r => r.ok ? new Kind(await r.arrayBuffer()) : null);
      files.set(name, file), file.catch(() => files.delete(name));
    }
    return files.get(name);
  };
}

// Which stations may have sent a cell of which only carrier and number are known? First those that this device has read there itself: operators change the numbers, and
// this is newer than any file. Else those that the file has for the operators whose messages it has read on this carrier; without any there is no guess.
async function by_number(env, device, load, origin) {
  const {results} = await env.DB.prepare("SELECT earfcn, pci, plmn, cell_id FROM numbers WHERE device = ?").bind(device).all(), own = new Map(), networks = new Map(), kept = new Map();
  const add = (map, key, value) => map.has(key) ? map.get(key).add(value) : map.set(key, new Set([value]));
  for (const c of results) add(own, `${c.earfcn} ${c.pci}`, `${c.plmn} ${Math.floor(c.cell_id / 256)}`), add(networks, c.earfcn, c.plmn);
  const numbers = loader(env, origin, Numbers, "-numbers.bin"), country = plmn => COUNTRIES[plmn.split("-")[0]];
  const find = async names => (await Promise.all([...names].map(async n => { const [plmn, number] = n.split(" "); return country(plmn) ? (await load(country(plmn)))?.find(plmn, +number) : null; }))).filter(Boolean);
  const look_up = async c => [await find(own.get(`${c.earfcn} ${c.pci}`) ?? []), await find((await Promise.all([...networks.get(c.earfcn) ?? []].map(async plmn =>
    ((country(plmn) && await numbers(country(plmn)))?.of(plmn, c.pci) ?? []).map(n => `${plmn} ${n}`)))).flat())];
  return async (c, near) => {
    const key = `${c.earfcn} ${c.pci}`;
    if (!kept.has(key)) kept.set(key, look_up(c));
    const [mine, file] = (await kept.get(key)).map(l => l.filter(near));
    return mine.length ? mine : file;
  };
}

// Stations that are not in the files: beaconDB, if BEACONDB is its address. Every answer is kept, so that a cell is asked for once in a long while, and only so many
// at a time; if it does not answer, it is left alone.
const FOUND_S = 60 * 86400, NOT_FOUND_S = 14 * 86400, AT_ONCE = 20;
function elsewhere(env) {
  if (!env.BEACONDB) return null;
  const answers = new Map();
  let left = AT_ONCE;
  const look_up = async (id, c) => {
    const kept = await env.DB.prepare("SELECT lat, lon, reach, asked FROM elsewhere WHERE cell = ?").bind(id).first();
    if (kept && kept.asked > now() - (kept.lat === null ? NOT_FOUND_S : FOUND_S)) return kept.lat === null ? null : kept;
    if (left-- <= 0) return null;
    const found = await ask_beacondb(env.BEACONDB, c);
    if (found === undefined) return left = 0, null;
    await env.DB.prepare("INSERT OR REPLACE INTO elsewhere VALUES (?,?,?,?,?)").bind(id, found?.lat ?? null, found?.lon ?? null, found?.reach ?? null, now()).run();
    return found;
  };
  return c => {
    if (c.tac === undefined) return null;
    const id = `${c.plmn} ${c.tac} ${c.cell_id}`;
    if (!answers.has(id)) answers.set(id, look_up(id, c));
    return answers.get(id);
  };
}

const whole = (v, least, most) => Number.isInteger(v) && v >= least && v <= most;

function cell(c) {
  if (typeof c !== "object" || !c || !whole(c.earfcn, 0, 262143) || !whole(c.pci, 0, 503)) throw new Error("a cell needs earfcn and pci");
  const out = {earfcn: c.earfcn, pci: c.pci};
  if (c.missing) return {...out, missing: true};
  if (Number.isFinite(c.snr)) out.snr = c.snr;
  if (Number.isFinite(c.after_us) && c.after_us >= 0 && c.after_us <= 5000) out.after_us = c.after_us;
  if (c.unconfirmed) out.unconfirmed = true;
  if (/^\d{3}-\d{2,3}$/.test(c.plmn) && whole(c.cell_id, 0, 2 ** 28 - 1)) Object.assign(out, {plmn: c.plmn, cell_id: c.cell_id}, whole(c.tac, 0, 65535) ? {tac: c.tac} : {});
  return out;
}

async function take(request, env, url) {
  const key = request.headers.get("authorization")?.match(/^Bearer (\S{20,200})$/)?.[1];
  const device = key && await env.DB.prepare("SELECT name FROM devices WHERE key_hash = ?").bind(await hash(key)).first("name");
  if (!device) return wrong(401, "no such key");
  if (+(request.headers.get("content-length") ?? Infinity) > LARGEST) return wrong(413, "too much at once");
  let list;
  try {
    const body = JSON.parse(await request.text());
    if (!Array.isArray(body.observations) || body.observations.length > MOST) throw new Error(`observations: a list of ${MOST} at most`);
    list = body.observations.map(o => {
      if (!whole(o.start, 0, 65535) || !whole(o.seconds, 0, 2 ** 32 - 1) || !Array.isArray(o.cells) || o.cells.length > 40) throw new Error("an observation needs start, seconds and cells");
      return {...o, cells: o.cells.map(cell)};
    });
  } catch (e) {
    return wrong(400, e.message);
  }
  // Without a time there is nothing to show. If only one end is known, it is somewhere on that side: shown there.
  const timed = list.filter(o => whole(o.timestamp ?? o.timestamp_latest, 1_600_000_000, now() + 3600)), load = loader(env, url.origin, Stations, ".bin"), ask = elsewhere(env), rows = [];
  const read = new Map();
  for (const o of timed) for (const c of o.cells) if (c.plmn && !c.missing) read.set(`${c.earfcn} ${c.pci} ${c.plmn} ${c.cell_id}`, [c, o.timestamp ?? o.timestamp_latest]);
  const learned = [...read.values()].map(([c, at]) => env.DB.prepare("INSERT INTO numbers VALUES (?,?,?,?,?,?) ON CONFLICT DO UPDATE SET seen = MAX(seen, excluded.seen)").bind(device, c.earfcn, c.pci, c.plmn, c.cell_id, at));
  for (let k = 0; k < learned.length; k += 100) await env.DB.batch(learned.slice(k, k + 100));
  // What is stored of the time around these observations: it helps them, and they help it. And what is around that helps, too, but stays as it is
  const starts = new Map(), stored = new Set();
  for (const o of timed) starts.has(o.start) ? starts.get(o.start).set(o.seconds, o) : starts.set(o.start, new Map([[o.seconds, o]]));
  const numbered = await by_number(env, device, load, url.origin);
  for (const [start, those] of starts) {
    const seconds = [...those.keys()], from = seconds.reduce((a, b) => Math.min(a, b)) - NEARBY_S, to = seconds.reduce((a, b) => Math.max(a, b)) + NEARBY_S;
    const {results} = await env.DB.prepare("SELECT second, cells, lat, lon FROM observations WHERE device = ? AND start = ? AND second BETWEEN ? AND ?").bind(device, start, from - NEARBY_S, to + NEARBY_S).all();
    for (const r of results) if (!those.has(r.second)) { const o = {start, seconds: r.second, cells: JSON.parse(r.cells), lat: r.lat, lon: r.lon}; those.set(r.second, o), stored.add(o); }
    const list = [...those.values()].sort((a, b) => a.seconds - b.seconds), places = await locate_all(list, load, ask, numbered, o => o.seconds >= from && o.seconds <= to);
    for (const [k, o] of list.entries()) {
      const p = places[k];
      if (!p) continue;
      if (stored.has(o)) {
        if (p.lat !== o.lat || p.lon !== o.lon)
          rows.push(env.DB.prepare("UPDATE observations SET lat = ?, lon = ?, radius = ?, stations = ?, unknown = ? WHERE device = ? AND start = ? AND second = ?").bind(p.lat, p.lon, p.radius, p.stations, p.unknown, device, start, o.seconds));
        continue;
      }
      const at = o.timestamp ?? o.timestamp_latest;
      rows.push(env.DB.prepare(`INSERT OR REPLACE INTO observations VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?)`).bind(device, start, o.seconds, at, Math.max(at, whole(o.timestamp_latest, at, 2 ** 40) ? o.timestamp_latest : at),
        whole(o.battery_mv, 0, 10000) ? o.battery_mv : null, Number.isFinite(o.battery_ma) ? o.battery_ma : null, JSON.stringify(o.cells), p.lat, p.lon, p.radius, p.stations, p.unknown));
    }
  }
  for (let k = 0; k < rows.length; k += 100) await env.DB.batch(rows.slice(k, k + 100));
  return json({device, stored: timed.length, without_time: list.length - timed.length});
}

async function show(env, url) {
  const device = url.searchParams.get("device"), [from, to] = ["from", "to"].map(k => Number(url.searchParams.get(k)));
  if (!device || !(to > from)) return wrong(400, "device, from and to, please");
  const {results} = await env.DB.prepare("SELECT at, at_latest, battery_mv, battery_ma, cells, lat, lon, radius, stations, unknown FROM observations WHERE device = ? AND at >= ? AND at < ? ORDER BY at, start, second LIMIT ?")
    .bind(device, from, to, MOST).all();
  return json(results.map(r => ({...r, cells: JSON.parse(r.cells)})));
}

async function api(request, env, url) {
  const what = `${request.method} ${url.pathname}`;
  if (what === "POST /api/observations") return take(request, env, url);
  if (!await may_look(request, env)) return wrong(401, "log in first");
  if (what === "GET /api/devices") {
    const {results} = await env.DB.prepare("SELECT d.name, COUNT(o.at) AS observations, MIN(o.at) AS first, MAX(o.at) AS last FROM devices d LEFT JOIN observations o ON o.device = d.name GROUP BY d.name ORDER BY d.name").all();
    return json({devices: results, keep_days: Number(env.KEEP_DAYS), beacondb: !!env.BEACONDB});
  }
  if (what === "GET /api/track") return show(env, url);
  if (what === "DELETE /api/track") {       // SameSite=Strict keeps others' pages from asking this
    const device = url.searchParams.get("device");
    if (!device) return wrong(400, "which device?");
    await env.DB.prepare("DELETE FROM numbers WHERE device = ?").bind(device).run();
    await env.DB.prepare("DELETE FROM elsewhere").run();        // that tells where somebody has been, too, and can be asked for again
    return json({deleted: (await env.DB.prepare("DELETE FROM observations WHERE device = ?").bind(device).run()).meta.changes});
  }
  return wrong(404, "no such thing");
}

const HEADERS = {
  "content-security-policy": "default-src 'self'; img-src 'self' data: https://tile.openstreetmap.org; style-src 'self'; frame-ancestors 'none'; form-action 'self'; base-uri 'none'",
  "referrer-policy": "strict-origin-when-cross-origin", "x-content-type-options": "nosniff", "x-robots-tag": "noindex, nofollow", "strict-transport-security": "max-age=31536000"};

async function answer(request, env) {
  const url = new URL(request.url);
  if (!env.VIEW_KEY || env.VIEW_KEY.length < 20) return wrong(500, "set the secret VIEW_KEY first, 20 characters or more");
  if (url.pathname.startsWith("/api/")) return api(request, env, url);
  if (request.method === "POST" && url.pathname === "/login") return log_in(request, env);
  if (request.method === "POST" && url.pathname === "/logout") return new Response(null, {status: 303, headers: {location: "/login", "set-cookie": `${COOKIE}=; Max-Age=0; Path=/; Secure; HttpOnly; SameSite=Strict`}});
  if (request.method !== "GET" && request.method !== "HEAD") return wrong(405, "no");
  if (url.pathname.startsWith("/cells/")) return wrong(404, "no such thing");
  if (!["/login", "/style.css"].includes(url.pathname) && !await may_look(request, env)) return Response.redirect(new URL("/login", url), 303);
  return env.ASSETS.fetch(request);
}

export default {
  async fetch(request, env) {
    const r = await answer(request, env).catch(e => (console.error(e), wrong(500, "something went wrong here"))), out = new Response(r.body, r);
    for (const [k, v] of Object.entries(HEADERS)) out.headers.set(k, v);
    if (!out.headers.has("cache-control") || new URL(request.url).pathname === "/") out.headers.set("cache-control", "no-store");
    return out;
  },
  async scheduled(_event, env) {
    const days = Number(env.KEEP_DAYS);
    if (days > 0) for (const old of ["observations WHERE at_latest", "elsewhere WHERE asked", "numbers WHERE seen"]) await env.DB.prepare(`DELETE FROM ${old} < ?`).bind(now() - days * 86400).run();
  },
};
