// SPDX-License-Identifier: AGPL-3.0-or-later
// A position from cells that were read and from cells that were only heard. Of the latter just the number is known (PCI, 0 to 503), and many stations have a cell of that
// number. So nothing is decided: such a cell speaks for every place that is near one of them. No identity comes out of this, only a better position.
// How often a station is heard at what distance comes from drives in Vienna (research/README.md, "Cells that were only heard").

const HEAD = 512, NUMBERS = 504, M_PER_DEG = 111195;

// cells/XX-numbers.bin.xz, unpacked: which stations have a cell of this number? research/build_numbers.py writes it.
export class Numbers {
  constructor(buffer) {
    const v = this.view = new DataView(buffer), text = new TextDecoder();
    this.networks = text.decode(new Uint8Array(buffer, 12, HEAD - 12)).replace(/\0+$/, "").split(" ");
    this.stations = HEAD + 4 * (NUMBERS * this.networks.length + 1);
    if (text.decode(new Uint8Array(buffer, 0, 8)) !== "LTENUMB1" || buffer.byteLength !== this.stations + 3 * v.getUint32(8, true)) throw new Error("not a file of numbers");
  }

  of(network, pci) {
    const net = this.networks.indexOf(network), out = [];
    if (net < 0) return out;
    const [from, to] = [0, 1].map(k => this.view.getUint32(HEAD + 4 * (NUMBERS * net + pci + k), true));
    for (let k = from; k < to; k++) out.push(this.view.getUint16(this.stations + 3 * k, true) + this.view.getUint8(this.stations + 3 * k + 2) * 65536);
    return out;
  }
}

// How likely it is to read a station's message, or to hear a cell without that, against right beside it; by distance in m, where the third nearest station of the network is DENSE m away. Where they
// stand less densely they are heard farther, about by the root of that. Both from research/distances.mjs; there, right beside a station fewer are only heard, as they are read: that is left out
export const DENSE = 400;
const MIDDLE = [100, 300, 500, 700, 900, 1150, 1500, 1950, 2600, 3500, 5000, 7500, 19500];
const READ = [1, 0.44, 0.12, 0.043, 0.016, 0.0039, 0.00075, 0.00016, 0.00015, 0.00006, 0.00001, 0.00001, 0.000003], ONLY_HEARD = [1, 1, 0.5, 0.23, 0.14, 0.046, 0.0074, 0.0036, 0.0014, 0.0013, 0.0009, 0.0008, 0.00006];
const STEP = 25, FAR = 20000, table = values => Float64Array.from({length: FAR / STEP + 1}, (_, k) => {
  const d = Math.min(Math.max(k * STEP, MIDDLE[0]), MIDDLE.at(-1)), i = Math.max(1, MIDDLE.findIndex(m => m >= d)), part = (d - MIDDLE[i - 1]) / (MIDDLE[i] - MIDDLE[i - 1]);
  return Math.exp(Math.log(values[i - 1]) * (1 - part) + Math.log(values[i]) * part);
});
const read = table(READ), only_heard = table(ONLY_HEARD);
const HALF = 6000, COARSE = 300, FINE = 100;    // m: the area looked at, and its steps
export const doubts = {read: 1e-4, heard: 0.1};  // nothing may be right: the station's place is wrong, or its number is another one by now

// Weak cells come and go: at one place each observation hears others, and the position would jump. So the observations up to half an hour before and after help each other. At rest an
// observation simply gets the cells of those that were probably made at the same place (joined). On the way that would be wrong, as the others were made elsewhere: there they are linked by how
// far one gets meanwhile (linked, below). Which of the two it is, the cells tell (at_rest). others: of the same start of the Pico, each with seconds and cells.
export const NEARBY_S = 1800, PERIOD = 5000;
export const apart = us => us - PERIOD * Math.round(us / PERIOD);
const middle = v => { const s = [...v].sort((a, b) => a - b), n = s.length; return (s[n >> 1] + s[(n - 1) >> 1]) / 2; };
const name = c => `${c.earfcn} ${c.pci}`, here = c => !c.missing && !c.unconfirmed;
export const names = cells => new Set(cells.filter(here).map(name));
// How many cells two observations have in common, and which part that is of all that they heard
const alike = (a, b) => { let same = 0; for (const x of a) if (b.has(x)) same++; return [same, same / Math.max(1, a.size + b.size - same)]; };
// Probably made at the same place: at least two cells are the same, and two fifths of all. Less is not enough: two strong cells accompany one for kilometres (research/README.md, "On foot")
const one_place = (a, b) => { const [same, part] = alike(a, b); return same >= 2 && part >= 0.4; };
const nearby = (one, others) => others.filter(o => o !== one && Math.abs(o.seconds - one.seconds) <= NEARBY_S);

export function at_rest(one, others) {
  const mine = names(one.cells), near = nearby(one, others);
  return 2 * near.filter(o => one_place(mine, names(o.cells))).length >= near.length;
}

// One that was read in any of them counts as read
export function joined(one, others) {
  const all = new Map(), mine = names(one.cells), together = [one, ...nearby(one, others).filter(o => one_place(mine, names(o.cells)))];
  for (const o of together) for (const c of o.cells.filter(here)) if (!all.has(name(c)) || (c.plmn && !all.get(name(c)).plmn)) all.set(name(c), c);
  const times = in_step(together.map(o => o.cells.filter(here)));
  return [...all.values()].map(({after_us, ...c}) => times.has(name(c)) ? {...c, after_us: times.get(name(c))} : c);
}

// When each cell was heard (after_us), of all these observations together. What counts is only the difference between two cells of a carrier, as the chip's clock begins anew with
// each change of channel. Sometimes it slips by some 10 us within an observation, too. So the observations are laid on top of each other by the cells that they have in common,
// and then the middle counts. Cells that are alone on their carrier have no time that says anything.
export function in_step(observations) {
  const carriers = new Map(), out = new Map();
  for (const cells of observations) {
    const own = new Map();
    for (const c of cells) if (c.after_us !== undefined) own.has(c.earfcn) ? own.get(c.earfcn).set(c.pci, c.after_us) : own.set(c.earfcn, new Map([[c.pci, c.after_us]]));
    for (const [earfcn, times] of own) carriers.has(earfcn) ? carriers.get(earfcn).push(times) : carriers.set(earfcn, [times]);
  }
  for (const [earfcn, list] of carriers) {
    list.sort((a, b) => b.size - a.size);        // the same order for all others: as it was
    const zero = list[0].values().next().value, all = new Map([...list[0]].map(([pci, t]) => [pci, [apart(t - zero)]]));
    for (let left = list.slice(1), more = true; more;) {
      more = false;
      left = left.filter(times => {
        const common = [...times].filter(([pci]) => all.has(pci));
        if (!common.length) return true;
        const first = apart(common[0][1] - middle(all.get(common[0][0]))), shift = first + middle(common.map(([pci, t]) => apart(t - middle(all.get(pci)) - first)));
        for (const [pci, t] of times) { const at = apart(t - shift); all.has(pci) ? all.get(pci).push(at) : all.set(pci, [at]); }
        more = true;
        return false;
      });
    }
    if (all.size > 1) for (const [pci, v] of all) out.set(`${earfcn} ${pci}`, Math.round(4 * middle(v)) / 4 + 0);
  }
  return out;
}

// The times tell more: a cell is heard 1 us later for each 300 m. When it was sent nobody says, but the stations of a network are in step if it has them so, and then the difference
// between two of them says how much farther one is than the other. That holds for the operators here as far as it could be measured (research/README.md, "Times").
// It is not taken for granted: slips is how often a time says nothing, because the clock has slipped, the station is not in step, or it is not where the file has it.
export const time = {own: 0.5, slips: 0.2, any: 20};     // us: how exact a time is; and what a time that says nothing would lie within
const M_PER_US = 299.8, BELL = 100, bell = Float64Array.from({length: 5 * BELL + 1}, (_, k) => Math.exp(-((k / BELL) ** 2) / 2));

// groups: of each carrier the cells, each with its time (at) and the stations that may have sent it, as x, y, the variance of the place, and which network; and whether it was read
function clocks(groups) {
  const all = groups.map(cells => {
    const list = cells.map(c => ({...c, sigma: c.stations.map(s => time.own ** 2 + s[2] / M_PER_US ** 2), way: new Float64Array(c.stations.length), part: new Float64Array(c.stations.length + 1)}));
    // Whose time tells when all was sent: those that were read, else all. Only few, as each costs time
    const sure = list.filter(c => c.read);
    return {list, from: (sure.length ? sure : list).slice(0, 5)};
  });
  return (x, y, wide) => {
    let product = 1;
    for (const {list, from} of all) {
      for (const c of list) {
        // How likely each of its stations is here, before the times
        let sum = c.part[c.stations.length] = c.read ? doubts.read : doubts.heard;
        for (let k = 0; k < c.stations.length; k++) {
          const s = c.stations[k], d2 = (x - s[0]) ** 2 + (y - s[1]) ** 2;
          c.way[k] = Math.sqrt(d2) / M_PER_US;
          sum += c.part[k] = (c.read ? read : only_heard)[Math.min(FAR, Math.sqrt(d2 + s[2]) / wide[s[3]]) / STEP | 0];
        }
        for (let k = 0; k <= c.stations.length; k++) c.part[k] /= sum;
      }
      let total = 0;
      for (const f of from) for (let j = 0; j <= f.stations.length; j++) {
        // The last one: none of these stations, but one that is some 500 m away as well
        const other = j === f.stations.length, sent = f.at - (other ? 1.7 : f.way[j]);
        let here = f.part[j];
        for (const c of list) {
          if (c === f) continue;
          const after = apart(c.at - sent), near = after > -3 && after < time.any ? 1 : time.slips;
          let fits = other ? near : c.part[c.stations.length] * near;
          if (!other) for (let k = 0; k < c.stations.length; k++) {
            const sigma = Math.sqrt(c.sigma[k] + f.sigma[j]), off = Math.abs(apart(after - c.way[k])) / sigma;
            fits += c.part[k] * (time.slips + (off < 5 ? (1 - time.slips) * time.any / (sigma * 2.5066) * bell[off * BELL | 0] : 0));
          }
          here *= fits;
        }
        total += here;
      }
      product *= total / from.length;
    }
    return product;
  };
}

// What one observation says about a place. around: where it is about, by the stations read alone. known: these, {lat, lon, reach}. heard: for each cell without a message the stations
// nearby that have its number. timed: for each carrier with several cells these, {at, read, stations}. spacing(network, lat, lon): how densely stations stand, see locate.js.
// x and y in m from around, to the east and to the north.
function likely({lat: lat0, lon: lon0}, known, heard, timed, spacing) {
  const east = M_PER_DEG * Math.cos(lat0 * Math.PI / 180);
  // One list of x, y and the station's own uncertainty after the other
  const networks = [], of = n => networks.includes(n) ? networks.indexOf(n) : networks.push(n) - 1;
  const flat = list => list.map(s => [(s.lon - lon0) * east, (s.lat - lat0) * M_PER_DEG, (s.reach / 3) ** 2, of(s.network)]);
  const one = flat(known), many = heard.map(flat).filter(l => l.length);
  const by_time = clocks(timed.map(cells => cells.map(c => ({...c, stations: flat(c.stations)}))));
  const wide = new Float64Array(networks.length);
  return (x, y) => {
    for (let k = 0; k < wide.length; k++) wide[k] = Math.sqrt(spacing(networks[k], lat0 + y / M_PER_DEG, lon0 + x / east) / DENSE);
    let all = by_time(x, y, wide);
    for (const [sx, sy, r, n] of one) all *= read[Math.min(FAR, Math.sqrt((x - sx) ** 2 + (y - sy) ** 2 + r) / wide[n]) / STEP | 0] + doubts.read;
    for (const list of many) {
      let sum = doubts.heard;
      for (const [sx, sy, r, n] of list) sum += only_heard[Math.min(FAR, Math.sqrt((x - sx) ** 2 + (y - sy) ** 2 + r) / wide[n]) / STEP | 0];
      all *= sum;
    }
    return all;
  };
}

// The place with the smallest distance to be expected
function best(X, Y, W) {
  let all = 0, x = 0, y = 0;
  for (let k = 0; k < W.length; k++) all += W[k], x += W[k] * X[k], y += W[k] * Y[k];
  x /= all, y /= all;
  for (let turn = 0; turn < 10; turn++) {
    let sum = 0, sx = 0, sy = 0;
    for (let k = 0; k < W.length; k++) { const w = W[k] / Math.max(Math.sqrt((X[k] - x) ** 2 + (Y[k] - y) ** 2), 60); sum += w, sx += w * X[k], sy += w * Y[k]; }
    x = sx / sum, y = sy / sum;
  }
  return [x, y];
}
// And the circle around it that holds 68 %
function circle(X, Y, W, x, y) {
  const rings = new Float64Array(2 * HALF / 10);
  let all = 0, inside = 0, ring = 0;
  for (let k = 0; k < W.length; k++) all += W[k], rings[Math.min(rings.length - 1, Math.sqrt((X[k] - x) ** 2 + (Y[k] - y) ** 2) / 10 | 0)] += W[k];
  while (ring < rings.length - 1 && (inside += rings[ring]) < 0.68 * all) ring++;
  return Math.max(10 * ring, 150);
}
const moved = ({lat, lon}, x, y) => ({lat: lat + y / M_PER_DEG, lon: lon + x / (M_PER_DEG * Math.cos(lat * Math.PI / 180))});

// One observation by itself, or several that were joined
export function estimate(around, known, heard, timed = [], spacing = () => DENSE) {
  const weight = likely(around, known, heard, timed, spacing), points = [];
  // Coarse first; then fine wherever there is something
  let most = 0;
  for (let x = -HALF; x <= HALF; x += COARSE) for (let y = -HALF; y <= HALF; y += COARSE) {
    const w = weight(x, y);
    points.push([x, y, w]), most = Math.max(most, w);
  }
  const X = [], Y = [], W = [];
  for (const [x, y, w] of points) {
    if (w < most / 150) { X.push(x), Y.push(y), W.push(9 * w); continue; }
    for (let i = -1; i < 2; i++) for (let j = -1; j < 2; j++) X.push(x + i * FINE), Y.push(y + j * FINE), W.push(weight(x + i * FINE, y + j * FINE));
  }
  const [x, y] = best(X, Y, W);
  return {...moved(around, x, y), radius: circle(X, Y, W, x, y)};
}

// On the way: each observation by itself says how likely each place is, on a map of SIDE x SIDE cells of CELL m around it. These maps are linked by how far one gets meanwhile, forward and backward,
// and in between stands what the observation says itself. The more cells two that follow each other have in common, the more likely it stayed (up to STAY); else it walked or rode, and rode the
// more likely the fewer they share. LOST: or all of this is wrong. What others say counts as its root (OTHERS), as their errors are much the same. For the circle, HONEST makes the maps flatter, what
// the observation says itself and what the others say: else it would promise too much. All of these were chosen with Vienna, the walk and the window of research/README.md together.
export const SIDE = 53, CELL = 150, WALK_MS = 1.4, RIDE_MS = 8, STAY = 0.9, LOST = 1e-3, OTHERS = 0.5, HONEST = [0.5, 0.15];
const PIECE = 150, LAP = 20;            // so many at once, as each map takes memory; and how many of the next ones still help
const spread = (map, metres) => {
  const sigma = Math.min(Math.max(metres / CELL, 0.3), SIDE), r = Math.min(SIDE - 1, Math.ceil(3 * sigma)), bell = Float64Array.from({length: r + 1}, (_, k) => Math.exp(-((k / sigma) ** 2) / 2));
  let sum = bell[0];
  for (let k = 1; k <= r; k++) sum += 2 * bell[k];
  const pass = (from, step, next) => {
    const out = new Float64Array(SIDE * SIDE);
    for (let line = 0; line < SIDE; line++) for (let i = 0; i < SIDE; i++) {
      const v = from[line * next + i * step] / sum;
      if (v < 1e-12) continue;
      for (let j = Math.max(0, i - r), end = Math.min(SIDE - 1, i + r); j <= end; j++) out[line * next + j * step] += v * bell[Math.abs(i - j)];
    }
    return out;
  };
  return pass(pass(map, 1, SIDE), SIDE, 1);
};
// list: of one start of the Pico, in order: {seconds, names, around (or null), known, heard, timed}, as above. Back come {lat, lon, radius}, or null
// if no station was read, not even by another one at the same place.
export function linked(list, spacing = () => DENSE) {
  if (list.length > PIECE + 2 * LAP) {
    const out = [];
    for (let k = 0; k < list.length; k += PIECE) { const from = Math.max(0, k - LAP); out.push(...linked(list.slice(from, k + PIECE + LAP), spacing).slice(k - from, k - from + PIECE)); }
    return out;
  }
  const first = list.find(o => o.around), half = SIDE >> 1, X = [], Y = [];
  if (!first) return list.map(() => null);
  for (let j = 0; j < SIDE; j++) for (let i = 0; i < SIDE; i++) X.push((i - half) * CELL), Y.push((j - half) * CELL);
  // Each has its own window, whole cells away from that of the one before
  const windows = [], says = [];
  let at = {...first.around, i: 0, j: 0};
  for (const o of list) {
    if (o.around) {
      const i = Math.round((o.around.lon - at.lon) * M_PER_DEG * Math.cos(at.lat * Math.PI / 180) / CELL), j = Math.round((o.around.lat - at.lat) * M_PER_DEG / CELL);
      at = {...moved(at, i * CELL, j * CELL), i: at.i + i, j: at.j + j};
    }
    windows.push(at);
    const weight = likely(at, o.known, o.heard, o.timed, spacing), map = Float64Array.from(X, (x, c) => weight(x, Y[c])), most = map.reduce((a, b) => Math.max(a, b));
    says.push(map.map(v => v / most));
  }
  const way = order => {
    const out = [];
    let now = new Float64Array(SIDE * SIDE).fill(1), last = null;
    for (const k of order) {
      if (last !== null) {
        const part = alike(list[k].names, list[last].names)[1], stays = STAY * part, rides = (1 - stays) * (1 - part), walks = 1 - stays - rides, s = Math.abs(list[k].seconds - list[last].seconds);
        const walk = spread(now, WALK_MS * s), ride = spread(now, RIDE_MS * s), di = windows[k].i - windows[last].i, dj = windows[k].j - windows[last].j, next = new Float64Array(SIDE * SIDE).fill(LOST / SIDE ** 2);
        for (let j = Math.max(0, -dj); j < Math.min(SIDE, SIDE - dj); j++) for (let i = Math.max(0, -di); i < Math.min(SIDE, SIDE - di); i++) {
          const from = (j + dj) * SIDE + i + di;
          next[j * SIDE + i] += stays * now[from] + walks * walk[from] + rides * ride[from];
        }
        now = next;
      }
      out[k] = now;
      now = now.map((v, c) => v * says[k][c] ** OTHERS);
      const sum = now.reduce((a, b) => a + b);
      now = now.map(v => v / sum), last = k;
    }
    return out;
  };
  const order = [...list.keys()], before = way(order), after = way([...order].reverse());
  return list.map((o, k) => {
    if (!o.around && !list.some(x => x.around && Math.abs(x.seconds - o.seconds) <= NEARBY_S && one_place(o.names, x.names))) return null;
    const others = before[k].map((v, c) => v * after[k][c]), [x, y] = best(X, Y, others.map((v, c) => v * says[k][c]));
    return {...moved(windows[k], x, y), radius: circle(X, Y, others.map((v, c) => v ** HONEST[1] * says[k][c] ** HONEST[0]), x, y)};
  });
}
