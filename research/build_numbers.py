#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Builds cells/XX-numbers.bin.xz from the same export as build_cells.py, after that: which base stations have a cell of a given number (PCI, 0 to 503)?
    build_numbers.py MLS-full-cell-export-final.csv.gz DE 262
For cells that were heard, but whose message could not be read (server/src/heard.js). Only stations that cells/XX.bin.xz has, and numbers seen since 2019:
operators do renumber their cells, and older ones were mostly wrong in the test.

The file: magic, number of entries, networks as text (512 bytes together, as in XX.bin); for each network and number where its stations begin (4 bytes each, and
one more for the end of the last); the stations, 3 bytes each."""

import calendar
import gzip
import lzma
import struct
import sys
from collections import defaultdict
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
from pi5scan import locate  # noqa: E402
from research.build_cells import THREE_DIGITS  # noqa: E402

HEADER = struct.Struct("<8sI500s")
SINCE = calendar.timegm((2019, 1, 1, 0, 0, 0))


def pack(networks: list[str], stations: dict[tuple[str, int], set[int]]) -> bytes:
    begins, entries = [0], b""
    parts = []
    for network in networks:
        for number in range(504):
            parts.append(b"".join(s.to_bytes(3, "little") for s in sorted(stations.get((network, number), ()))))
            begins.append(begins[-1] + len(parts[-1]) // 3)
    entries = b"".join(parts)
    return HEADER.pack(b"LTENUMB1", begins[-1], " ".join(networks).encode()) + struct.pack(f"<{len(begins)}I", *begins) + entries


def main() -> None:
    path, country, codes = sys.argv[1], sys.argv[2], set(sys.argv[3:])
    files, stations = locate.load(f"{next(iter(codes))}-01"), defaultdict(set)
    with gzip.open(path, "rt") if path.endswith(".gz") else open(path) as f:
        for line in f:
            if not line.startswith("LTE,"):
                continue
            _, mcc, mnc, _, cell, number, _, _, _, _, _, _, updated = line.split(",", 13)[:13]
            if mcc not in codes or not number or not 0 <= int(number) < 504 or not 256 <= int(cell) < 2**28 or int(updated) < SINCE:
                continue
            network = f"{mcc}-{int(mnc):0{3 if mcc in THREE_DIGITS else 2}}"
            if files.find(network, int(cell) >> 8):
                stations[network, int(number)].add(int(cell) >> 8)
    networks = sorted({n for n, _ in stations})
    data = pack(networks, stations)
    out = locate.CELLS / f"{country}-numbers.bin.xz"
    out.write_bytes(lzma.compress(data, preset=9 | lzma.PRESET_EXTREME))
    print(f"{country}: {sum(map(len, stations.values()))} entries of {len(networks)} networks, {len(data)} bytes, {out.stat().st_size} compressed")


if __name__ == "__main__":
    main()
