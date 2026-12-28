// SPDX-License-Identifier: AGPL-3.0-or-later
import assert from "node:assert/strict";
import {test} from "node:test";
import {MIDDLE_S, SMOOTH_S, compare, during, metres, read_gpx, route, sums, where} from "../public/track.js";

const point = (lat, lon, time) => `<trkpt lon="${lon}" lat='${lat}'><ele>34</ele><time>${time}</time><extensions><hr>90</hr></extensions></trkpt>`;
const T = Date.parse("2026-12-27T12:00:00Z") / 1000, north = m => 50 + m / 111195;

test("reads a GPX file, whatever the order", () => {
  const track = read_gpx(`<?xml version="1.0"?><gpx><trk><trkseg>${point(50.001, 8, "2026-12-27T12:01:00Z")}${point(50, 8, "2026-12-27T13:00:00+01:00")}<trkpt lat="1" lon="2"></trkpt></trkseg></trk></gpx>`);
  assert.deepEqual(track, [{t: T, lat: 50, lon: 8}, {t: T + 60, lat: 50.001, lon: 8}]);
  for (const wrong of ["", "<gpx></gpx>", `<gpx>${point(50, 8, "never")}</gpx>`]) assert.throws(() => read_gpx(wrong), /GPX/);
});

test("where one was", () => {
  const track = [{t: 0, lat: 50, lon: 8}, {t: 10, lat: 50.0001, lon: 8}, {t: 600, lat: 50.0001, lon: 8}, {t: 900, lat: 50.01, lon: 8}];
  assert.ok(Math.abs(where(track, 5).lat - 50.00005) < 1e-9);
  assert.equal(where(track, 300).lat, 50.0001);         // a pause at one place
  assert.equal(where(track, 700), null);                // a gap on the way
  assert.deepEqual([where(track, -1), where(track, 901)], [null, null]);
  assert.equal(where(track, 900).lat, 50.01);
});

test("how far off", () => {
  const track = [{t: T, lat: 50, lon: 8}, {t: T + 3600, lat: 50, lon: 8}], o = (at, m, more = {}) => ({at, at_latest: at, lat: m === null ? null : north(m), lon: 8, radius: 250, ...more});
  const seen = [o(T, 100), o(T + 60, 200), o(T + 120, 300), o(T + 180, 400), o(T + 240, null), o(T + 300, 100, {at_latest: T + 900}), o(T + 3600 - MIDDLE_S + 1, 100)], c = compare(seen, track);
  assert.deepEqual(c.map(x => x && Math.round(x.off)), [100, 200, 300, 400, null, null, null]);
  const s = sums(seen, c);
  assert.deepEqual([s.count, ...[s.half, s.most, s.nearly_all, s.farthest].map(Math.round), s.inside], [4, 200, 300, 400, 400, 0.5]);
  assert.equal(sums(seen, seen.map(() => null)), null);
});

test("only what was observed while the track was recorded", () => {
  const track = [{t: T, lat: 50, lon: 8}, {t: T + 600, lat: 50, lon: 8}], at = [-120, -MIDDLE_S - 1, -MIDDLE_S, 0, 300, 600 - MIDDLE_S, 601 - MIDDLE_S, 900];
  assert.deepEqual(during(at.map(s => ({at: T + s})), track).map(o => o.at - T), [-MIDDLE_S, 0, 300, 600 - MIDDLE_S]);
});

test("the way that the observations tell", () => {
  // Straight north, 80 m a minute; the positions jump 200 m to the left and to the right of it
  const o = (k, more = {}) => ({at: T + 60 * k, at_latest: T + 60 * k, lat: north(80 * k), lon: 8 + (k % 2 ? 1 : -1) * 200 / 71470, radius: 300, ...more}), true_place = k => ({lat: north(80 * k), lon: 8});
  const seen = Array.from({length: 30}, (_, k) => o(k)), [way, ...none] = route(seen);
  assert.deepEqual([none.length, way.length], [0, 30]);
  assert.ok(way.slice(3, 27).every((p, k) => metres(p, true_place(k + 3)) < 20));
  assert.equal(way[7].at, seen[7].at);
  // One without a position or without a time is not part of it; and a long pause is no way
  const pieces = route([o(0), o(1, {lat: null, lon: null}), o(2, {at_latest: T + 900}), o(3), o(40), o(41)]);
  assert.deepEqual(pieces.map(p => p.map(x => (x.at - T) / 60)), [[0, 3], [40, 41]]);
  // The surer one counts more; and one that is far away in time hardly at all
  const [two] = route([o(0, {lon: 8}), o(1, {lon: 8.01, radius: 3000}), o(20, {lon: 9})]);
  assert.ok(two[0].lon < 8.001 && two[1].lon < 8.005 && Math.abs(two[2].lon - 9) < 1e-9 && SMOOTH_S < 600);
  assert.deepEqual(route([]), []);
});
