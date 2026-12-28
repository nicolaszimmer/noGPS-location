// SPDX-License-Identifier: AGPL-3.0-or-later
import assert from "node:assert/strict";
import {test} from "node:test";
import {stays} from "../public/stays.js";

const o = (at, lat, more = {}) => ({at, at_latest: at + 10, lat, lon: lat === null ? null : 8, radius: lat === null ? null : 430, stations: lat === null ? 0 : 2, cells: [{plmn: "262-01"}], ...more});

test("in a row at one place is one stay", () => {
  const s = stays([o(0, 50), o(300, 50.001), o(600, 50.02), o(900, 50.02, {battery_mv: 3900, cells: [{plmn: "262-02"}, {missing: true}]})]);
  assert.deepEqual(s.map(x => [x.from, x.to, x.count]), [[0, 300, 2], [600, 900, 2]]);
  assert.ok(Math.abs(s[0].lat - 50.0005) < 1e-9);
  assert.deepEqual([s[1].networks, s[1].battery, s[1].unsure], [["262-01", "262-02"], 3900, 10]);
});

test("a short silence does not end it, a long one does", () => {
  assert.equal(stays([o(0, 50), o(300, null), o(600, 50)]).length, 1);
  assert.equal(stays([o(0, 50), ...Array.from({length: 9}, (_, k) => o(300 + 300 * k, null)), o(3000, 50)]).length, 3);
  assert.deepEqual(stays([]), []);
});
