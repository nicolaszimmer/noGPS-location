# SPDX-License-Identifier: AGPL-3.0-or-later
"""Hints from cell numbers (PCI): whose cell may it be that does not say so itself? A hint, never a proof.
    python3 research/cell_numbers.py FOLDER,FOLDER,... PCI,PCI,...
The folders hold recordings of cells whose identity could be read (probe --cells). They tell where this is; the PCIs asked for are looked up
around there. Prints networks and distances, no places and no identities.
    python3 research/cell_numbers.py --build MLS-full-cell-export-final.csv.gz
makes the data file DE-numbers.bin.xz anew (some minutes): the LTE cells of Germany in the last export of the Mozilla Location Service (public domain, March 2024) that came with their
number: 12 bytes each, sorted by it. 0 to 503 is all there is, so numbers return every few kilometres."""

import csv
import gzip
import json
import lzma
import subprocess
import sys
import time
from math import cos, hypot, radians
from pathlib import Path
from statistics import median

HERE = Path(__file__).resolve().parent
DATA = HERE / "DE-numbers.bin.xz"
NAMES = {1: "Telekom", 2: "Vodafone", 3: "O2", 7: "O2 (formerly E-Plus)", 10: "railway", 20: "railway", 72: "Ericsson", 78: "Telekom (private)"}


def build(path):
    rows = []
    with gzip.open(path, "rt") if path.endswith(".gz") else open(path) as f:
        for r in csv.reader(line for line in f if line.startswith("LTE,262,")):
            net, cell, number, lon, lat = int(r[2]), int(r[4]), int(r[5] or -1), float(r[6]), float(r[7])
            if 0 <= number < 504 and 0 < cell < 1 << 28 and net in NAMES and 47.2 < lat < 55.1 and 5.8 < lon < 15.1:
                rows.append((number, net, int((lat - 47.2) / 7.9 * 2**17), int((lon - 5.8) / 9.3 * 2**18), cell,
                             time.gmtime(int(r[12])).tm_year - 2000, min(7, int(r[9]).bit_length() // 2)))
    data = b"".join((p << 83 | n << 76 | la << 59 | lo << 41 | c << 13 | y << 7 | s).to_bytes(12, "big") for p, n, la, lo, c, y, s in sorted(rows))
    DATA.write_bytes(lzma.compress(data, preset=6))
    print(f"{len(rows)} cells")


def cells():
    data = lzma.decompress(DATA.read_bytes())
    for at in range(0, len(data), 12):
        v = int.from_bytes(data[at:at + 12], "big")
        yield (v >> 83, v >> 76 & 127, 47.2 + ((v >> 59 & 0x1FFFF) + .5) / 2**17 * 7.9, 5.8 + ((v >> 41 & 0x3FFFF) + .5) / 2**18 * 9.3,
               v >> 13 & 0xFFFFFFF, 2000 + (v >> 7 & 63), v & 7)


def heard(folders):
    """(network, identity) -> PCI of every cell that said it itself"""
    out = {}
    for folder in (Path(f).expanduser() for f in folders):
        for c in json.loads((folder / "results.json").read_text())["cells"]:
            if not c["found"]:
                continue
            path = folder / c["file"]
            r = subprocess.run([HERE.parent / "build/lte_stack", "--crystal", str(-c["slow_ppb"]), "--rate", str(c["rate"]), path,
                                path.with_suffix(".places"), str(c["khz"]), str(c["pci"])], capture_output=True, text=True, check=True)
            d = json.loads(r.stdout)
            for plmn in d.get("plmn", []):
                if plmn.startswith("262-"):
                    out[int(plmn[4:]), d["cell_id"]] = c["pci"]
    return out


def main():
    if sys.argv[1] == "--build":
        return build(sys.argv[2])
    known, asked = heard(sys.argv[1].split(",")), [int(p) for p in sys.argv[2].split(",")]
    every = list(cells())
    places = []
    for (network, identity), pci in known.items():
        same = [c for c in every if c[1] == network and c[4] == identity]
        site = [c for c in every if c[1] == network and c[4] >> 8 == identity >> 8]
        print(f"PCI {pci}, {NAMES[network]} by its own message: " + (
            f"in the data, number there: {same[0][0]}, last seen {same[0][5]}" if same else "not in the data") + f"; {len(site)} cells of its base station are")
        if same or site:
            use = same or site
            places.append((median(c[2] for c in use), median(c[3] for c in use)))
    if not places:
        raise SystemExit("none of the cells heard is in the data: no place to look around")
    lat, lon = (median(p[i] for p in places) for i in (0, 1))
    away = lambda c: hypot((c[2] - lat) * 111.2, (c[3] - lon) * 111.2 * cos(radians(lat)))        # noqa: E731
    if len(places) > 1:
        print(f"these stations are up to {max(hypot((a - c) * 111.2, (b - d) * 68) for a, b in places for c, d in places):.1f} km apart")
    near = [(away(c), c) for c in every if abs(c[2] - lat) < 0.1 and abs(c[3] - lon) < 0.2]
    for pci in asked:
        print(f"\nPCI {pci}:")
        for km in (1.5, 3, 6):
            hits = sorted((d, c) for d, c in near if c[0] == pci and d < km)
            by = {}
            for d, c in hits:
                by.setdefault(NAMES[c[1]], []).append(d)
            total = {NAMES[n]: sum(d < km and c[1] == n for d, c in near) for n in {c[1] for _, c in near}}
            print(f"  within {km} km: " + ("; ".join(f"{n}: {len(d)}, nearest {d[0]:.1f} km" for n, d in sorted(by.items(), key=lambda x: x[1][0])) or "none")
                  + "   (by chance: " + ", ".join(f"{n} {t / 504:.1f}" for n, t in sorted(total.items(), key=lambda x: -x[1])[:4]) + ")")


if __name__ == "__main__":
    main()
