#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Builds cells/XX.bin.xz from the Mozilla Location Service's last cell export (public domain, March 2024):
    https://archive.org/details/MLS_Full_Cell_Export_Final   (1.6 GB; SHA1 968af9dd8aa461e85aedcc9bf33657d34d54eeee)
    build_cells.py MLS-full-cell-export-final.csv.gz US 310 311 312 313 314 315 316
Reading it takes some minutes. A new country needs a line in FRAMES here and in COUNTRIES in pi5scan/locate.py.

Better for yourself: with OpenCelliD's newer places on top (https://opencellid.org, a free account; its file for the country, here 262):
    build_cells.py MLS-full-cell-export-final.csv.gz DE 262 --newer 262.csv.gz
That goes to cells/own/, which counts more than cells/ and is not part of this repository: OpenCelliD's data is under CC BY-SA 4.0. If you pass the file on or show
others what comes from it, name OpenCelliD and the licence, and pass it on under the same one."""

import argparse
import gzip
import lzma
import json
import sys
from bisect import bisect_left
from collections import Counter, defaultdict
from pathlib import Path
from statistics import median

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
from pi5scan import locate  # noqa: E402

THREE_DIGITS = {str(m) for m in range(310, 317)} | {"302", "334", "338", "342", "344", "346", "348", "350", "352", "354", "356", "358",
                                                 "360", "365", "366", "376", "708", "714", "722", "732", "750"}


# South, west, north, east. Entries outside are wrong.
FRAMES = {"DE": (47.2, 5.8, 55.1, 15.1), "AT": (46.3, 9.5, 49.1, 17.2), "CH": (45.8, 5.9, 47.9, 10.6),
          "GB": (49.8, -8.7, 60.9, 1.8), "US": (17.6, -180.0, 71.5, -64.5)}


ANOTHER_PLACE = 1500        # m


def read(path: str, codes: set[str]):
    with gzip.open(path, "rt") if path.endswith(".gz") else open(path) as f:
        for line in f:
            if not line.startswith("LTE,"):
                continue
            _, mcc, mnc, _, cell, _, lon, lat = line.split(",", 8)[:8]
            if mcc in codes and 256 <= int(cell) < 2**28:
                yield f"{mcc}-{int(mnc):0{3 if mcc in THREE_DIGITS else 2}}", int(cell), float(lat), float(lon)


def middle(at: list[tuple[float, float]]) -> tuple[float, float, float]:
    """Of a station's cells, and how far they lie from it"""
    lat, lon = median(a for a, _ in at), median(b for _, b in at)
    return lat, lon, median(locate.distance(lat, lon, a, b) for a, b in at)


def join(old: dict[int, list[tuple[float, float]]], new: dict[int, list[tuple[float, float]]]) -> list[tuple[float, float]]:
    """The places of a station's cells from two sources: each cell's newer one. If they do not agree where the station is, only the newer source counts."""
    def places(cells):
        return [place for some in cells.values() for place in some]         # a cell can be listed twice, in two areas
    if old and new and locate.distance(*middle(places(old))[:2], *middle(places(new))[:2]) > ANOTHER_PLACE:
        return places(new)
    return places({**old, **new})


def main() -> None:
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("export")
    p.add_argument("country", choices=FRAMES)
    p.add_argument("codes", nargs="+")
    p.add_argument("--newer", metavar="FILE", help="OpenCelliD's file; the result goes to cells/own/")
    args = p.parse_args()
    country, codes, sources = args.country, set(args.codes), []
    for path in filter(None, (args.export, args.newer)):
        places = defaultdict(lambda: defaultdict(list))
        for network, cell, lat, lon in read(path, codes):
            places[network, cell >> 8][cell].append((lat, lon))
        sources.append(places)
    first, last = sources[0], sources[1] if args.newer else {}
    cells = {k: join(first.get(k, {}), last.get(k, {})) for k in {**first, **last}}
    count = Counter(network for network, _ in cells)
    south, west, north, east = FRAMES[country]
    networks = sorted(n for n, k in count.most_common(60) if k >= 100)     # the rest: typing errors and test networks
    stations, dropped = [], 0
    for (network, number), at in cells.items():
        if network not in networks:
            continue
        lat, lon, spread = middle(at)
        cls = bisect_left(locate.SPREAD, spread) if len(at) > 1 else 2
        if cls == len(locate.SPREAD) or not (south <= lat <= north and west <= lon <= east):
            dropped += 1        # its cells are all over the place
        else:
            stations.append((networks.index(network), number, lat, lon, cls))
    frame = (south, west, north - south, east - west)
    data = locate.pack(networks, frame, stations)
    out = locate.CELLS / ("own" if args.newer else "") / f"{country}.bin.xz"
    out.parent.mkdir(exist_ok=True)
    if args.newer:
        (out.parent / f"{country}.json").write_text(json.dumps({"source": "OpenCelliD", "url": "https://opencellid.org", "license": "CC BY-SA 4.0",
                                                               "license_url": "https://creativecommons.org/licenses/by-sa/4.0/"}) + "\n")
    out.write_bytes(lzma.compress(data, preset=9 | lzma.PRESET_EXTREME))
    print(f"{country}: {len(stations)} stations of {len(networks)} networks, {dropped} dropped, {len(data)} bytes, {out.stat().st_size} compressed")


if __name__ == "__main__":
    main()
