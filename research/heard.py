#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""The places of the Vienna drives (see accuracy.py) with every band 7 cell the scanner heard, for heard.mjs:
    python3 research/heard.py Vienna-full-4G-5G-dataset-v1.0.5.zip | node research/heard.mjs"""

import csv
import io
import json
import sys
import zipfile
from collections import defaultdict
from datetime import datetime
from pathlib import Path
from statistics import median

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
from pi5scan import locate  # noqa: E402

rows, places = defaultdict(list), []
with zipfile.ZipFile(sys.argv[1]) as z:
    name = next(n for n in z.namelist() if n.endswith("scanner_data_lte.csv"))
    for r in csv.DictReader(io.TextIOWrapper(z.open(name), "utf-8")):
        if r["cell_id"] and 2620e3 < float(r["frequency_khz"]) < 2690e3 and r["cinr_db"]:
            rows[int(datetime.fromisoformat(r["time"]).timestamp()) // 15].append(r)
for at, some in sorted(rows.items()):
    lat, lon, cells = [float(r["latitude"]) for r in some], [float(r["longitude"]) for r in some], defaultdict(lambda: -99.0)
    if locate.distance(min(lat), min(lon), max(lat), max(lon)) < 150:
        for r in some:
            key = r["operator"], int(float(r["frequency_khz"])), int(float(r["pci"])), int(float(r["cell_id"]))
            cells[key] = max(cells[key], float(r["cinr_db"]))
        places.append([some[0]["time"][:10], median(lat), median(lon), [[*k, v] for k, v in cells.items()]])
json.dump(places, sys.stdout)
