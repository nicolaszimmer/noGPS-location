#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""How far off is pi5scan/locate.py? Measured with other people's drive tests, which have both cell identities and GPS.
    accuracy.py vienna Vienna-full-4G-5G-dataset-v1.0.5.zip    https://doi.org/10.5281/zenodo.21372657 (CC BY 4.0)
    accuracy.py edinburgh 276814f83450.csv                     https://github.com/melrosenetworks/cellular-mobility-research-dataset
Vienna: a scanner like this one. Only what a Pi 5 can hear counts: band 7, signal to interference of -4 dB or more. The cells
heard within 15 seconds and 150 m make one position. Edinburgh: a phone, one cell at a time, band 7."""

import csv
import io
import sys
import zipfile
from collections import defaultdict
from datetime import datetime
from pathlib import Path
from statistics import median

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
from pi5scan import locate  # noqa: E402

# The data set hides the operators' names; the stations' places tell. B's two networks: which one a cell sends is not in the data
VIENNA = {"A": ["232-01"], "B": ["232-05", "232-10"], "C": ["232-03"]}


def vienna(path):
    with zipfile.ZipFile(path) as z:
        name = next(n for n in z.namelist() if n.endswith("scanner_data_lte.csv"))
        places = defaultdict(list)
        for r in csv.DictReader(io.TextIOWrapper(z.open(name), "utf-8")):
            if r["cell_id"] and 2620e3 < float(r["frequency_khz"]) < 2690e3 and r["cinr_db"] and float(r["cinr_db"]) >= -4:
                places[int(datetime.fromisoformat(r["time"]).timestamp()) // 15].append(r)
    for rows in places.values():
        lat, lon = [float(r["latitude"]) for r in rows], [float(r["longitude"]) for r in rows]
        if locate.distance(min(lat), min(lon), max(lat), max(lon)) < 150:
            cells = {(r["operator"], int(float(r["cell_id"]))) for r in rows}
            yield median(lat), median(lon), [{"plmn": VIENNA[op], "cell_id": c} for op, c in sorted(cells)]


def edinburgh(path):
    with open(path, newline="") as f:
        for r in csv.DictReader(f):
            if r["cid"] and 2750 <= int(float(r["arfcn"])) < 3450:
                yield float(r["latitude"]), float(r["longitude"]), [{"plmn": [f"{r['mcc']}-{int(r['mnc']):02}"], "cell_id": int(float(r["cid"]))}]


def main() -> None:
    files, results, places = {}, defaultdict(list), 0
    original = locate.load

    def load(network, folder):
        if network[:3] not in files:
            files[network[:3]] = original(network, folder)
        return files[network[:3]]
    locate.load = load
    for lat, lon, cells in {"vienna": vienna, "edinburgh": edinburgh}[sys.argv[1]](sys.argv[2]):
        places += 1
        fix, _ = locate.locate(cells)
        if fix:
            error = locate.distance(fix.lat, fix.lon, lat, lon)
            for group in ("all", f"{min(len(fix.stations), 3)}{'+' if len(fix.stations) > 2 else ''} station(s)"):
                results[group].append((error, fix.radius))
    print(f"{places} places, {len(results['all'])} with a position ({100 * len(results['all']) / places:.1f} %)")
    print(f"{'':14}{'places':>7}  {'50 %':>6} {'68 %':>6} {'90 %':>6}   inside the radius given")
    for group, r in sorted(results.items(), key=lambda x: (x[0] != "all", x[0])):
        errors = sorted(e for e, _ in r)
        print(f"{group:14}{len(r):7}  " + " ".join(f"{errors[int(p * len(r))]:4.0f} m" for p in (0.5, 0.68, 0.9))
              + f"   {100 * sum(e <= rad for e, rad in r) / len(r):.0f} % (median radius {median(rad for _, rad in r):.0f} m)")


if __name__ == "__main__":
    main()
