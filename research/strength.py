#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Would signal strengths make pi5scan/locate.py better, or the middle of each single cell instead of its station's place? Measured in Vienna, see accuracy.py.
    strength.py Vienna-full-4G-5G-dataset-v1.0.5.zip [MLS-full-cell-export-final.csv.gz]
Without operator B, whose two networks the data set does not tell apart."""

import csv
import gzip
import io
import sys
import zipfile
from collections import defaultdict
from datetime import datetime
from math import cos, hypot, radians
from pathlib import Path
from statistics import median

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
from pi5scan import locate  # noqa: E402

NETWORK = {"A": "232-01", "C": "232-03"}
M_PER_DEG = locate.M_PER_DEG


def places(path):
    """What accuracy.py takes, with the strengths: latitude, longitude, {network, cell: mean RSRP}"""
    rows = defaultdict(list)
    with zipfile.ZipFile(path) as z:
        name = next(n for n in z.namelist() if n.endswith("scanner_data_lte.csv"))
        for r in csv.DictReader(io.TextIOWrapper(z.open(name), "utf-8")):
            if r["cell_id"] and 2620e3 < float(r["frequency_khz"]) < 2690e3 and r["cinr_db"] and float(r["cinr_db"]) >= -4:
                rows[int(datetime.fromisoformat(r["time"]).timestamp()) // 15].append(r)
    for some in rows.values():
        lat, lon, cells = [float(r["latitude"]) for r in some], [float(r["longitude"]) for r in some], defaultdict(list)
        if locate.distance(min(lat), min(lon), max(lat), max(lon)) < 150:
            for r in some:
                if r["operator"] in NETWORK:
                    cells[NETWORK[r["operator"]], int(float(r["cell_id"]))].append(float(r["rsrp_dbm"]))
            yield median(lat), median(lon), {c: sum(v) / len(v) for c, v in cells.items()}


def middle(points):
    """The geometric median of latitude, longitude, weight"""
    lat0, lon0, _ = points[0]
    east, x, y = M_PER_DEG * cos(radians(lat0)), 0.0, 0.0
    flat = [((lon - lon0) * east, (lat - lat0) * M_PER_DEG, w) for lat, lon, w in points]
    for step in range(40):
        near = [w / (max(hypot(px - x, py - y), 30) if step else 1) for px, py, w in flat]
        x, y = (sum(n * p[i] for n, p in zip(near, flat)) / sum(near) for i in (0, 1))
    return lat0 + y / M_PER_DEG, lon0 + x / east


def main() -> None:
    stations, found, own = locate.load("232-01"), [], {}
    for lat, lon, cells in places(sys.argv[1]):
        heard = {}
        for (network, cell), rsrp in cells.items():
            s = stations.find(network, cell >> 8)
            if s and (s not in heard or rsrp > heard[s][1]):
                heard[s] = cell, rsrp
        if heard:
            found.append((lat, lon, heard))
    if len(sys.argv) > 2:
        with gzip.open(sys.argv[2], "rt") as f:
            for r in csv.DictReader(f):
                if r["radio"] == "LTE" and r["mcc"] == "232" and int(r["samples"]) >= 5:
                    own[f"232-{int(r['net']):02}", int(r["cell"])] = float(r["lat"]), float(r["lon"])

    def weaker(heard, rsrp):
        return max(r for _, r in heard.values()) - rsrp

    def toward(part):
        def point(heard, s, cell, _):
            lat, lon = own.get((s.network, cell), (s.lat, s.lon))
            return s.lat + part * (lat - s.lat), s.lon + part * (lon - s.lon), 1 / s.reach
        return point
    ways = {"as locate.py does it": lambda heard, s, cell, rsrp: (s.lat, s.lon, 1 / s.reach)}
    for db in (3, 6, 10, 20):
        ways[f"half the weight for each {db} dB less"] = lambda heard, s, cell, rsrp, db=db: (s.lat, s.lon, 2 ** (-weaker(heard, rsrp) / db) / s.reach)
    ways["only the strongest"] = lambda heard, s, cell, rsrp: (s.lat, s.lon, float(not weaker(heard, rsrp)))
    if own:
        ways |= {f"{part:.0%} of the way to the cell's own middle": toward(part) for part in (0.3, 0.5, 1)}
    print(f"{len(found)} places\n{'':42}   50 %   68 %   90 %   with 2 or more stations")
    for name, way in ways.items():
        errors = defaultdict(list)
        for lat, lon, heard in found:
            e = locate.distance(*middle([p for p in (way(heard, s, *v) for s, v in heard.items()) if p[2] > 0]), lat, lon)
            errors[0].append(e)
            if len(heard) > 1:
                errors[1].append(e)
        print(f"{name:42}" + "   ".join(" ".join(f"{sorted(e)[int(p * len(e))]:4.0f} m" for p in (0.5, 0.68, 0.9)) for _, e in sorted(errors.items())))


if __name__ == "__main__":
    main()
