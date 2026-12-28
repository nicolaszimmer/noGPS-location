#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""How far off are a Pico's positions? Compares its log with a GPS track of the same way, from a phone or a sports watch.
    ./pi5-lte-scan log --json > way.json                    # the Pico is connected again
    python3 research/track.py way.gpx way.json              # the track, exported as GPX
Everything stays on this computer. It prints distances and numbers of cells, no places, no times of day and no identities. --each: a line for each observation.

It also looks at the times (after_us): a cell farther away is heard later, 1 us for 300 m. If the stations of a network send at the same moment, the difference between two of
them tells how much farther one is, and three would give a position without looking at strengths. The track says how much farther each one really was."""

import argparse
import json
import sys
import xml.etree.ElementTree as ET
from bisect import bisect
from collections import Counter, defaultdict
from datetime import datetime
from itertools import combinations
from pathlib import Path
from statistics import median

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
from pi5scan import heard, locate  # noqa: E402

GAP_S, UNSURE_S = 120, 30       # between two points of the track; and how well the Pico's time has to be known
PAUSE_M = 30                    # many apps note nothing while one stands still: a gap that ends where it began is none
M_PER_US = 299.79


def track(path: str) -> list[tuple[float, float, float]]:
    """Seconds since 1970, latitude, longitude"""
    points = {}
    for p in ET.parse(path).iter():
        when = next((c.text for c in p if c.tag.rpartition("}")[2] == "time"), None) if p.tag.rpartition("}")[2] == "trkpt" else None
        if when:
            at = datetime.fromisoformat(when.strip().replace("Z", "+00:00"))
            if at.tzinfo is None:
                raise SystemExit("the track's times do not say in which time zone they are")
            points[at.timestamp()] = float(p.get("lat")), float(p.get("lon"))
    if len(points) < 2:
        raise SystemExit("no track with times in this file")
    return [(t, *points[t]) for t in sorted(points)]


def where(points, at: float) -> tuple[float, float] | None:
    k = bisect(points, (at,))
    if not 0 < k < len(points):
        return None
    (t0, *a), (t1, *b) = points[k - 1], points[k]
    if t1 - t0 > GAP_S and locate.distance(*a, *b) > PAUSE_M:
        return None
    part = (at - t0) / (t1 - t0)
    return a[0] + part * (b[0] - a[0]), a[1] + part * (b[1] - a[1])


class Finder:
    """As the server does it, see locate_all in server/src/locate.js: at rest an observation gets the cells of those around it at the same place, too; on the way they are linked. Numbers that this
    Pico has read itself count first, then those of cells/, for the operators known on the carrier."""

    def __init__(self, observations, folder: Path = locate.CELLS):
        self.folder, self.files, self.numbers, self.own, self.networks, self.done = folder, {}, {}, defaultdict(set), defaultdict(set), {}
        for c in (c for o in observations for c in o["cells"] if "plmn" in c and not c.get("missing")):
            network = self.network(c)
            self.own[c["earfcn"], c["pci"]].add((network, c["cell_id"] >> 8))
            self.networks[c["earfcn"]].add(network)

    @staticmethod
    def network(c) -> str:
        return c["plmn"] if isinstance(c["plmn"], str) else c["plmn"][0]

    def station(self, network, number):
        country = network.partition("-")[0]
        if country not in self.files:
            self.files[country], self.numbers[country] = locate.load(network, self.folder), heard.load(network, self.folder)
        return self.files[country] and self.files[country].find(network, number)

    def spacing(self, network, lat, lon):
        self.station(network, 0)
        file = self.files[network.partition("-")[0]]
        return file.spacing(network, lat, lon) if file else heard.DENSE

    def read(self, cells):
        """The stations whose cells were read, and the position by them alone, or None"""
        known = {s for c in cells if "plmn" in c and not c.get("missing") for s in [self.station(self.network(c), c["cell_id"] >> 8)] if s}
        return list(known), locate.combine([[s] for s in sorted(known, key=lambda s: (s.network, s.number))])

    def heard(self, cells, around):
        """For each other cell the stations around that may have sent it; and when the cells of a carrier were heard"""
        others, carriers = [], defaultdict(list)

        def with_time(c, read, stations):
            if "after_us" in c and stations:
                carriers[c["earfcn"]].append((c["after_us"], read, stations))
        for c in cells:
            if c.get("unconfirmed") or c.get("missing"):
                continue
            if "plmn" in c:
                with_time(c, True, [s for s in [self.station(self.network(c), c["cell_id"] >> 8)] if s])
                continue
            named = [self.own.get((c["earfcn"], c["pci"]), set()), set()]
            for network in self.networks.get(c["earfcn"], ()):
                self.station(network, 0)
                numbers = self.numbers[network.partition("-")[0]]
                named[1] |= {(network, n) for n in numbers.of(network, c["pci"])} if numbers else set()
            for names in named:
                near = [s for s in (self.station(*n) for n in sorted(names)) if s and locate.distance(s.lat, s.lon, around.lat, around.lon) < heard.NEAR]
                if near:
                    others.append(near)
                    with_time(c, False, near)
                    break
        return others, [some for some in carriers.values() if len(some) > 1]

    def together(self, cells):
        """The position by all these cells (lat, lon, radius), or None; and how many of them were only heard, but of use"""
        key = json.dumps([[c["earfcn"], c["pci"], c.get("cell_id"), c.get("after_us")] for c in cells])
        if key not in self.done:
            known, fix = self.read(cells)
            others, timed = self.heard(cells, fix) if fix else ([], [])
            self.done[key] = fix and (heard.estimate(fix, known, others, timed, self.spacing) if len(known) > 1 or others else (fix.lat, fix.lon, fix.radius)), len(others)
        return self.done[key]

    def all(self, observations) -> dict:
        """For each observation, by start and seconds: its position, and how many of the cells only heard were of use"""
        out, stretches = {}, []
        observations = sorted(observations, key=lambda o: (o["start"], o["seconds"]))
        moves = []
        for k, o in enumerate(observations):
            if heard.at_rest(o, observations):
                out[o["start"], o["seconds"]] = self.together(heard.joined(o, observations))
            else:
                moves.append(k)
        # What is on the way, and twenty more before and after it; without a gap of half an hour
        for k in sorted({n for m in moves for n in range(max(0, m - 20), min(len(observations), m + 21))}):
            o = observations[k]
            if stretches and stretches[-1][-1] == k - 1 and observations[k - 1]["start"] == o["start"] and o["seconds"] - observations[k - 1]["seconds"] <= heard.NEARBY_S:
                stretches[-1].append(k)
            else:
                stretches.append([k])
        for stretch in stretches:
            some, here = [self.read(observations[k]["cells"]) for k in stretch], None
            alone = sum(fix is not None for _, fix in some) < 2
            here = next((fix for _, fix in some if fix), None)
            chain = []
            for k, (known, fix) in zip(stretch, some):
                here = fix or here
                others, timed = self.heard(observations[k]["cells"], here) if here else ([], [])
                chain.append({**observations[k], "around": fix, "known": known, "heard": others, "timed": timed})
            for k, o, place in zip(stretch, chain, [None] * len(chain) if alone else heard.linked(chain, self.spacing)):
                if k in moves and (o["start"], o["seconds"]) not in out:
                    out[o["start"], o["seconds"]] = self.together(heard.joined(observations[k], observations)) if alone else (place, len(o["heard"]))
        return out


def compare(points, observations, finder):
    """For each observation on the way: a dict with what is known of it"""
    positions = finder.all(observations)
    for o in observations:
        begin, latest = o["timestamp"], o["timestamp_latest"]
        if begin is None or latest is None:
            yield {"why": "its time is not known"}
            continue
        if latest < points[0][0] or begin > points[-1][0]:
            continue
        if latest - begin > UNSURE_S:
            yield {"why": "its time is not known well enough"}
            continue
        middle, took = (begin + latest) / 2 + o["took_s"] / 2, o["took_s"]
        here, before, after = (where(points, middle + d) for d in (0, -took / 2, took / 2))
        if not here or not before or not after:
            yield {"why": "the track has a gap there"}
            continue
        cells = [c for c in o["cells"] if not c.get("missing")]
        out = {"at": middle, "here": here, "heard": cells, "cells": len(cells), "read": sum("plmn" in c for c in cells), "moved": locate.distance(*before, *after), "took": took}
        old, (new, out["used"]) = finder.read(cells)[1], positions[o["start"], o["seconds"]]
        if old and new:
            out |= {"old": locate.distance(old.lat, old.lon, *here), "new": locate.distance(*new[:2], *here), "old_radius": old.radius, "radius": new[2]}
        else:
            out["why"] = "no cell heard" if not cells else "no message read" if not out["read"] else "the stations read are not in the data"
        yield out


def times(rows, finder) -> dict:
    """For every two stations read on one carrier: how much later the one was heard than the other, and how much later it should have been, us. Between carriers the
    chip's clock begins anew, so that is of no use."""
    pairs = defaultdict(list)
    for r in rows:
        cells = {}
        for c in r.get("heard", ()):
            if "plmn" in c and "after_us" in c:
                station = finder.station(finder.network(c), c["cell_id"] >> 8)
                if station:
                    cells.setdefault((c["earfcn"], station.network, station.number), (c["after_us"], locate.distance(station.lat, station.lon, *r["here"]) / M_PER_US))
        for (a, (after, way)), (b, (after2, way2)) in combinations(sorted(cells.items()), 2):
            if a[0] == b[0]:
                pairs[a, b].append(((after2 - after + 2500) % 5000 - 2500, way2 - way))
    return pairs


def about_times(rows, finder) -> list[str]:
    pairs = times(rows, finder)
    if not pairs:
        return ["Times: never two stations read on one carrier at once"]
    names, lines = {}, ["Times: two stations read on one carrier at once. later: how much later the second one was heard; way: how much later it should be by its distance"]
    for (a, b), seen in sorted(pairs.items(), key=lambda x: -len(x[1])):
        for s in (a, b):
            names.setdefault(s[1:], f"S{len(names) + 1}")
        off = [later - way for later, way in seen]
        middle, ways = median(off), [way for _, way in seen]
        lines.append(f"  {names[a[1:]]:>4} and {names[b[1:]]:<4}{len(seen):4} times   later {min(x for x, _ in seen):+6.1f} to {max(x for x, _ in seen):+6.1f} us   way {min(ways):+6.1f} to {max(ways):+6.1f} us   "
                     f"later - way {middle:+6.1f} us, half within {median(abs(o - middle) for o in off):4.1f} us of that")
    everything = [later - way for seen in pairs.values() for later, way in seen]
    lines.append(f"  all: later - way is within 1 us {100 * sum(abs(o) < 1 for o in everything) / len(everything):.0f} %, within 3 us {100 * sum(abs(o) < 3 for o in everything) / len(everything):.0f} % "
                 f"of {len(everything)} times. Near 0: the stations send at the same moment; always the same: their clocks are apart, but steady")
    return lines


def report(rows, finder, each=False) -> str:
    placed, lines = [r for r in rows if "new" in r], []
    if each:
        lines.append("  min  cells  read  moved  stations alone  with the others  circle")
        begin = min((r["at"] for r in rows if "at" in r), default=0)
        for r in rows:
            if "at" in r:
                lines.append(f"{(r['at'] - begin) / 60:5.0f} {r['cells']:6} {r['read']:5} {r['moved']:4.0f} m  " + (f"{r['old']:12.0f} m {r['new']:14.0f} m {r['radius']:5} m" if "new" in r else r["why"]))
    lines.append(f"{len(rows)} observations on the way, {len(placed)} with a position")
    lines += [f"  {n} without: {why}" for why, n in Counter(r["why"] for r in rows if "why" in r).most_common()]

    def line(name, some):
        def at(key):
            v = sorted(r[key] for r in some)
            return "/".join(f"{v[int(p * len(v))]:.0f}" for p in (0.5, 0.68, 0.9)) + " m"
        return (f"  {name:34}{len(some):4}   {at('old'):>18}   {at('new'):>18}   " +
                f"{100 * sum(r['new'] <= r['radius'] for r in some) / len(some):3.0f} %")
    if placed:
        lines += ["50, 68 and 90 % of the positions are within:", f"  {'':34}{'':4}   {'the stations read':>18}   {'and other cells':>18}   inside the circle"]
        speed = lambda r: r["moved"] / max(r["took"], 1) * 3.6        # noqa: E731
        for name, some in (("all", placed), ("standing or on foot (under 7 km/h)", [r for r in placed if speed(r) < 7]), ("faster", [r for r in placed if speed(r) >= 7]),
                           ("one cell read", [r for r in placed if r["read"] == 1]), ("two or more read", [r for r in placed if r["read"] > 1]),
                           ("others helped", [r for r in placed if r["used"]])):
            if some:
                lines.append(line(name, some))
    lines += about_times(rows, finder)
    known, numbered = Counter(), Counter()
    for (_, pci), names in finder.own.items():
        for network, number in names:
            known[network] += 1
            numbered[network, "station"] += bool(finder.station(network, number))
            numbers = finder.numbers.get(network.partition("-")[0])
            numbered[network, "number"] += bool(numbers) and number in numbers.of(network, pci)
    if known:
        lines.append("Cells read in the whole log, by network: how many stations are in the data, and how many have this cell's number there")
        lines += [f"  {n}: {k} cells, {numbered[n, 'station']} stations known, {numbered[n, 'number']} with the number" for n, k in sorted(known.items())]
    return "\n".join(lines)


def main() -> None:
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("track", metavar="WAY.gpx")
    p.add_argument("log", metavar="WAY.json")
    p.add_argument("--each", action="store_true", help="a line for each observation, too")
    args = p.parse_args()
    observations, points = json.loads(Path(args.log).read_text())["observations"], track(args.track)
    finder = Finder(observations)
    rows = list(compare(points, observations, finder))
    if not rows:
        raise SystemExit("no observation of this log was made during the track")
    print(report(rows, finder, args.each))


if __name__ == "__main__":
    main()
