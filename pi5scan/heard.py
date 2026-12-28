# SPDX-License-Identifier: AGPL-3.0-or-later
"""A position from cells that were read and from cells of which only the number is known: server/src/heard.js in Python, for a computer without the server. What
is behind it is explained there; server/test/heard.test.mjs checks that both say the same."""

import lzma
import struct
from math import ceil, cos, exp, floor, log, radians, sqrt
from pathlib import Path
from statistics import median
from typing import NamedTuple

from . import locate

HEAD, NUMBERS = 512, 504
MIDDLE = (100, 300, 500, 700, 900, 1150, 1500, 1950, 2600, 3500, 5000, 7500, 19500)
READ = (1, 0.44, 0.12, 0.043, 0.016, 0.0039, 0.00075, 0.00016, 0.00015, 0.00006, 0.00001, 0.00001, 0.000003)
ONLY_HEARD = (1, 1, 0.5, 0.23, 0.14, 0.046, 0.0074, 0.0036, 0.0014, 0.0013, 0.0009, 0.0008, 0.00006)
DENSE = 400
STEP, FAR, NEAR = 25, 20000, 9000
HALF, COARSE, FINE = 6000, 300, 100
DOUBT_READ, DOUBT_HEARD = 1e-4, 0.1
NEARBY_S, PERIOD = 1800, 5000
OWN, SLIPS, ANY, M_PER_US = 0.5, 0.2, 20, 299.8        # the times, see heard.js
SIDE, CELL, WALK_MS, RIDE_MS, STAY, LOST, OTHERS, HONEST, PIECE, LAP = 53, 150, 1.4, 8, 0.9, 1e-3, 0.5, (0.5, 0.15), 150, 20       # on the way, see heard.js


class Numbers:
    """cells/XX-numbers.bin.xz, see research/build_numbers.py"""

    def __init__(self, data: bytes):
        magic, count, names = struct.unpack_from("<8sI500s", data)
        self.networks = names.rstrip(b"\0").decode().split()
        self.data, self.first = data, HEAD + 4 * (NUMBERS * len(self.networks) + 1)
        if magic != b"LTENUMB1" or len(data) != self.first + 3 * count:
            raise locate.LocateError("not a file of numbers")

    def of(self, network: str, pci: int) -> list[int]:
        if network not in self.networks:
            return []
        begin, end = struct.unpack_from("<2I", self.data, HEAD + 4 * (NUMBERS * self.networks.index(network) + pci))
        return [int.from_bytes(self.data[self.first + 3 * k:self.first + 3 * k + 3], "little") for k in range(begin, end)]


def load(network: str, folder: Path = locate.CELLS) -> Numbers | None:
    path = folder / f"{locate.COUNTRIES.get(network.partition('-')[0])}-numbers.bin.xz"
    return Numbers(lzma.decompress(path.read_bytes())) if path.exists() else None


def _table(values: tuple[float, ...]) -> list[float]:
    out = []
    for k in range(FAR // STEP + 1):
        d = min(max(k * STEP, MIDDLE[0]), MIDDLE[-1])
        i = max(1, next(i for i, m in enumerate(MIDDLE) if m >= d))
        part = (d - MIDDLE[i - 1]) / (MIDDLE[i] - MIDDLE[i - 1])
        out.append(exp(log(values[i - 1]) * (1 - part) + log(values[i]) * part))
    return out


_read, _only_heard = _table(READ), _table(ONLY_HEARD)
_BELL = 100
_bell = [exp(-(k / _BELL) ** 2 / 2) for k in range(5 * _BELL + 1)]


def apart(us: float) -> float:
    return us - PERIOD * floor(us / PERIOD + 0.5)


def _here(o):
    return {(c["earfcn"], c["pci"]): c for c in o["cells"] if not c.get("missing") and not c.get("unconfirmed")}


def _alike(a, b) -> tuple[int, float]:
    same = sum(k in b for k in a)
    return same, same / max(1, len(a) + len(b) - same)


def _one_place(a, b) -> bool:
    same, part = _alike(a, b)
    return same >= 2 and part >= 0.4


def _nearby(one, others):
    return [o for o in others if o is not one and o["start"] == one["start"] and abs(o["seconds"] - one["seconds"]) <= NEARBY_S]


def at_rest(one: dict, others) -> bool:
    """Were most of the observations around made at the same place? Then joined() is right for it, else linked()"""
    mine, near = _here(one), _nearby(one, others)
    return 2 * sum(_one_place(mine, _here(o)) for o in near) >= len(near)


def joined(one: dict, others) -> list[dict]:
    """The cells of an observation, and of those around it that were probably made at the same place"""
    mine, out = _here(one), {}
    together = [mine] + [theirs for theirs in map(_here, _nearby(one, others)) if _one_place(mine, theirs)]
    for cells in together:
        for k, c in cells.items():
            if k not in out or ("plmn" in c and "plmn" not in out[k]):
                out[k] = c
    times = in_step([list(cells.items()) for cells in together])
    return [{x: v for x, v in c.items() if x != "after_us"} | ({"after_us": times[k]} if k in times else {}) for k, c in out.items()]


def in_step(observations) -> dict:
    """When each cell was heard, of several observations together; for those that are not alone on their carrier"""
    carriers, out = {}, {}
    for cells in observations:
        own = {}
        for (earfcn, pci), c in cells:
            if "after_us" in c:
                own.setdefault(earfcn, {})[pci] = c["after_us"]
        for earfcn, times in own.items():
            carriers.setdefault(earfcn, []).append(times)
    for earfcn, some in carriers.items():
        first, *left = sorted(some, key=len, reverse=True)
        zero = next(iter(first.values()))
        every, more = {pci: [apart(t - zero)] for pci, t in first.items()}, True
        while more:
            more, waiting = False, []
            for times in left:
                common = [(pci, t) for pci, t in times.items() if pci in every]
                if not common:
                    waiting.append(times)
                    continue
                begin = apart(common[0][1] - median(every[common[0][0]]))
                shift = begin + median(apart(t - median(every[pci]) - begin) for pci, t in common)
                for pci, t in times.items():
                    every.setdefault(pci, []).append(apart(t - shift))
                more = True
            left = waiting
        if len(every) > 1:
            out |= {(earfcn, pci): floor(4 * median(v) + 0.5) / 4 for pci, v in every.items()}
    return out


def _clocks(groups):
    """How well the times of the cells fit a place"""
    every = []
    for cells in groups:
        some = [(at, read, stations, [OWN ** 2 + s[2] / M_PER_US ** 2 for s in stations]) for at, read, stations in cells]
        every.append((some, ([k for k, c in enumerate(some) if c[1]] or list(range(len(some))))[:5]))

    def fit(x, y, wide):
        product = 1.0
        for some, sure in every:
            ways, parts = [], []
            for _, read, stations, _ in some:
                far2 = [(x - s[0]) ** 2 + (y - s[1]) ** 2 for s in stations]
                part = [(_read if read else _only_heard)[int(min(FAR, sqrt(d + s[2]) / wide[s[3]]) / STEP)] for d, s in zip(far2, stations)] + [DOUBT_READ if read else DOUBT_HEARD]
                total = part[-1] + sum(part[:-1])
                ways.append([sqrt(d) / M_PER_US for d in far2])
                parts.append([p / total for p in part])
            total = 0.0
            for f in sure:
                for j in range(len(ways[f]) + 1):
                    other = j == len(ways[f])
                    sent, here = some[f][0] - (1.7 if other else ways[f][j]), parts[f][j]
                    for c, (at, _, _, variance) in enumerate(some):
                        if c == f:
                            continue
                        after = apart(at - sent)
                        near = 1 if -3 < after < ANY else SLIPS
                        fits = near if other else parts[c][-1] * near
                        if not other:
                            for k, way in enumerate(ways[c]):
                                sigma = sqrt(variance[k] + some[f][3][j])
                                off = abs(apart(after - way)) / sigma
                                fits += parts[c][k] * (SLIPS + ((1 - SLIPS) * ANY / (sigma * 2.5066) * _bell[int(off * _BELL)] if off < 5 else 0))
                        here *= fits
                    total += here
            product *= total / len(sure)
        return product
    return fit


def _likely(around, known, heard, timed, spacing):
    """What one observation says about a place, x and y m from around"""
    east = locate.M_PER_DEG * cos(radians(around.lat))

    def flat(stations):
        return [((s.lon - around.lon) * east, (s.lat - around.lat) * locate.M_PER_DEG, (s.reach / 3) ** 2, s.network) for s in stations]
    one, many = flat(known), [flat(stations) for stations in heard if stations]
    networks = {s.network for stations in (known, *heard, *(l for cells in timed for _, _, l in cells)) for s in stations}

    by_time = _clocks([[(at, read, flat(stations)) for at, read, stations in cells] for cells in timed])

    def weight(x, y):
        lat, lon = around.lat + y / locate.M_PER_DEG, around.lon + x / east
        wide = {n: sqrt(spacing(n, lat, lon) / DENSE) for n in networks}
        product = by_time(x, y, wide)
        for sx, sy, r, n in one:
            product *= _read[int(min(FAR, sqrt((x - sx) ** 2 + (y - sy) ** 2 + r) / wide[n]) / STEP)] + DOUBT_READ
        for stations in many:
            product *= DOUBT_HEARD + sum(_only_heard[int(min(FAR, sqrt((x - sx) ** 2 + (y - sy) ** 2 + r) / wide[n]) / STEP)] for sx, sy, r, n in stations)
        return product
    return weight


def _best(points) -> tuple[float, float]:
    """The place with the smallest distance to be expected. points: x, y, weight"""
    total = sum(w for _, _, w in points)
    x, y = (sum(p[2] * p[i] for p in points) / total for i in (0, 1))
    for _ in range(10):
        near = [w / max(sqrt((px - x) ** 2 + (py - y) ** 2), 60) for px, py, w in points]
        x, y = (sum(n * p[i] for n, p in zip(near, points)) / sum(near) for i in (0, 1))
    return x, y


def _circle(points, x, y) -> int:
    """What holds 68 % around it"""
    rings, total = [0.0] * (2 * HALF // 10), 0.0
    for px, py, w in points:
        rings[min(len(rings) - 1, int(sqrt((px - x) ** 2 + (py - y) ** 2) / 10))] += w
        total += w
    inside, ring = 0.0, 0
    while ring < len(rings) - 1:
        inside += rings[ring]
        if inside >= 0.68 * total:
            break
        ring += 1
    return max(10 * ring, 150)


class _At(NamedTuple):
    lat: float
    lon: float
    i: int = 0
    j: int = 0

    def moved(self, x, y) -> tuple[float, float]:
        return self.lat + y / locate.M_PER_DEG, self.lon + x / (locate.M_PER_DEG * cos(radians(self.lat)))


def _dense(*_):
    return DENSE


def estimate(around, known: list[locate.Station], heard: list[list[locate.Station]], timed=(), spacing=_dense) -> tuple[float, float, int]:
    """Latitude, longitude, radius of one observation, or of several that were joined. around: where it is about (lat, lon); known: the stations read; heard: for each other cell the stations
    nearby with its number; timed: for each carrier with several cells these: when it was heard (us), whether it was read, the stations that may have sent it.
    spacing(network, lat, lon): how densely stations stand, see locate.Stations"""
    weight = _likely(around, known, heard, timed, spacing)
    coarse = [(x, y, weight(x, y)) for x in range(-HALF, HALF + 1, COARSE) for y in range(-HALF, HALF + 1, COARSE)]
    most, points = max(w for _, _, w in coarse), []
    for x, y, w in coarse:
        if w < most / 150:
            points.append((x, y, 9 * w))
        else:
            points += [(x + i, y + j, weight(x + i, y + j)) for i in (-FINE, 0, FINE) for j in (-FINE, 0, FINE)]
    x, y = _best(points)
    return *_At(around.lat, around.lon).moved(x, y), _circle(points, x, y)


def _spread(cells, metres):
    sigma = min(max(metres / CELL, 0.3), SIDE)
    r = min(SIDE - 1, ceil(3 * sigma))
    bell = [exp(-(k / sigma) ** 2 / 2) for k in range(r + 1)]
    total = bell[0] + 2 * sum(bell[1:])
    bell = [b / total for b in bell]
    for step, line in ((1, SIDE), (SIDE, 1)):
        out = [0.0] * (SIDE * SIDE)
        for k in range(SIDE):
            for i in range(SIDE):
                v = cells[k * line + i * step]
                if v / total < 1e-12:
                    continue
                for j in range(max(0, i - r), min(SIDE - 1, i + r) + 1):
                    out[k * line + j * step] += v * bell[abs(i - j)]
        cells = out
    return cells


def linked(some: list[dict], spacing=_dense) -> list[tuple[float, float, int] | None]:
    """On the way: observations of one start of the Pico, in order, linked by how far one gets meanwhile. Each: seconds, cells, around (or None), known, heard, timed, as above"""
    if len(some) > PIECE + 2 * LAP:
        out = []
        for k in range(0, len(some), PIECE):
            first = max(0, k - LAP)
            out += linked(some[first:k + PIECE + LAP], spacing)[k - first:k - first + PIECE]
        return out
    begin = next((o["around"] for o in some if o["around"]), None)
    if not begin:
        return [None] * len(some)
    half, at = SIDE // 2, _At(begin.lat, begin.lon)
    grid = [((i - half) * CELL, (j - half) * CELL) for j in range(SIDE) for i in range(SIDE)]
    windows, says, names = [], [], [_here(o) for o in some]
    for o in some:
        if o["around"]:
            i = floor((o["around"].lon - at.lon) * locate.M_PER_DEG * cos(radians(at.lat)) / CELL + 0.5)
            j = floor((o["around"].lat - at.lat) * locate.M_PER_DEG / CELL + 0.5)
            at = _At(*at.moved(i * CELL, j * CELL), at.i + i, at.j + j)
        windows.append(at)
        weight = _likely(at, o["known"], o["heard"], o["timed"], spacing)
        cells = [weight(x, y) for x, y in grid]
        most = max(cells)
        says.append([v / most for v in cells])

    def way(order):
        out, now, last = [None] * len(some), [1.0] * len(grid), None
        for k in order:
            if last is not None:
                part, s = _alike(names[k], names[last])[1], abs(some[k]["seconds"] - some[last]["seconds"])
                stays = STAY * part
                rides = (1 - stays) * (1 - part)
                walks = 1 - stays - rides
                walk, ride, then = _spread(now, WALK_MS * s), _spread(now, RIDE_MS * s), [LOST / SIDE ** 2] * len(grid)
                di, dj = windows[k].i - windows[last].i, windows[k].j - windows[last].j
                for j in range(max(0, -dj), min(SIDE, SIDE - dj)):
                    for i in range(max(0, -di), min(SIDE, SIDE - di)):
                        f = (j + dj) * SIDE + i + di
                        then[j * SIDE + i] += stays * now[f] + walks * walk[f] + rides * ride[f]
                now = then
            out[k] = now
            now = [v * w ** OTHERS for v, w in zip(now, says[k])]
            total = sum(now)
            now, last = [v / total for v in now], k
        return out
    before, after, out = way(range(len(some))), way(range(len(some) - 1, -1, -1)), []
    for k, o in enumerate(some):
        if not o["around"] and not any(x["around"] and abs(x["seconds"] - o["seconds"]) <= NEARBY_S and _one_place(names[k], names[n]) for n, x in enumerate(some)):
            out.append(None)
            continue
        others = [a * b for a, b in zip(before[k], after[k])]
        x, y = _best([(*p, v * w) for p, v, w in zip(grid, others, says[k])])
        out.append((*windows[k].moved(x, y), _circle([(*p, v ** HONEST[1] * w ** HONEST[0]) for p, v, w in zip(grid, others, says[k])], x, y)))
    return out
