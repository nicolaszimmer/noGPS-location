#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""How much farther than the straight line does a cell's signal travel? The phones of the Vienna drives (see accuracy.py) know, as the network tells them their timing advance.
Then, for times.mjs, the scanner's places with the cells heard, and where these really stand:
    python3 research/times.py Vienna-full-4G-5G-dataset-v1.0.5.zip > times.json && node research/times.mjs times.json"""

import csv
import io
import json
import subprocess
import sys
import zipfile
from collections import defaultdict
from pathlib import Path
from statistics import median

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
from pi5scan import locate  # noqa: E402

STEP_M = 78.07          # of the timing advance: 16 / 30.72 us, there and back


def table(z, ending):
    return csv.DictReader(io.TextIOWrapper(z.open(next(n for n in z.namelist() if n.endswith(ending))), "utf-8"))


def part(values, p):
    return sorted(values)[int(p * len(values))]


with zipfile.ZipFile(sys.argv[1]) as z:
    stands = {int(r["cell_id"]): (float(r["latitude"]), float(r["longitude"])) for r in table(z, "cell_info_final_lte.csv") if r["cell_id"]}
    squares = defaultdict(list)         # of some 50 m: what a phone says there many times in a row counts once
    for r in table(z, "phone_data_lte.csv"):
        if r["timing_advance"] and r["cell_id"] and r["latitude"] and int(float(r["cell_id"])) in stands:
            cell, lat, lon = int(float(r["cell_id"])), float(r["latitude"]), float(r["longitude"])
            squares[r["operator"], cell, round(lat * 2000), round(lon * 1400)].append((STEP_M * float(r["timing_advance"]), locate.distance(lat, lon, *stands[cell])))
detours = defaultdict(list)
for (operator, *_), some in squares.items():
    way, straight = (median(x) for x in zip(*some))
    if straight < 5000 and abs(way - straight) < 3000:
        detours[operator].append(way - straight)
for operator, v in sorted(detours.items()):
    middle = median(v)
    off = [abs(x - middle) for x in v]
    print(f"{operator}: {len(v)} squares; the way is {middle:.0f} m longer than the straight line, 68 % within {part(off, .68):.0f} m of that, 90 % within {part(off, .9):.0f} m", file=sys.stderr)
places = json.loads(subprocess.run([sys.executable, Path(__file__).with_name("heard.py"), sys.argv[1]], capture_output=True, check=True).stdout)
# C's are left out: 90 % within 365 m. Whether its signals or the places given for its cells are the reason, these data do not say
json.dump({"places": places, "stands": stands, "detours": [x - median(detours[o]) for o in "AB" for x in detours[o]]}, sys.stdout)
