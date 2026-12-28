# SPDX-License-Identifier: AGPL-3.0-or-later
"""research/track.py: a Pico's log against a GPS track"""

import contextlib
import io
import json
import re
import tempfile
import unittest
from datetime import UTC, datetime, timedelta, timezone
from pathlib import Path
from unittest import mock

from pi5scan import heard, locate
from research import track

AT = 1798300000


def gpx(points, zone=UTC, form="{}", space=' xmlns="http://www.topografix.com/GPX/1/1"'):
    return f'<?xml version="1.0"?><gpx{space}><metadata><time>2026-01-01T00:00:00Z</time></metadata><trk><trkseg>' + "".join(
        f'<trkpt lat="{lat}" lon="{lon}"><time>{form.format(datetime.fromtimestamp(AT + t, zone).isoformat())}</time></trkpt>' for t, lat, lon in points) + "</trkseg></trk></gpx>"


class Track(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.gpx, self.log = Path(tmp.name, "way.gpx"), Path(tmp.name, "way.json")
        stations, numbers = locate.load("262-01"), heard.load("262-01")

        def of(pci):        # a file of your own (cells/own/) need not have every station that has a number
            return [s for s in (stations.find("262-01", n) for n in numbers.of("262-01", pci)) if s]
        # A station, and another one 400 to 900 m away that alone has a cell of this number around
        for pci in range(504):
            for one in of(pci)[:40]:
                near = [s for s in of(pci) if locate.distance(one.lat, one.lon, s.lat, s.lon) < heard.NEAR]
                if one.reach < 800 and len(near) == 1:
                    self.other, self.pci = one, pci
                    around = [s for p in range(0, 504, 9) for s in of(p)
                              if s.reach < 800 and 400 < locate.distance(one.lat, one.lon, s.lat, s.lon) < 900]
                    if around:
                        self.one = around[0]
                        return

    def cell(self, station, **more):
        return {"earfcn": 3050, "pci": 499, "snr": 3.0, "plmn": station.network, "tac": 1, "cell_id": station.number * 256 + 1, **more}

    def seen(self, t, *cells, unsure=0, **more):
        return {"timestamp": AT + t, "timestamp_latest": AT + t + unsure, "start": abs(t), "seconds": t, "took_s": 20.0, "cells": list(cells), **more}

    def run_it(self, points, observations, *more, **how):
        self.gpx.write_text(gpx(points, **how))
        self.log.write_text(json.dumps({"device": "bicycle", "observations": observations}))
        out = io.StringIO()
        with contextlib.redirect_stdout(out), mock.patch("sys.argv", ["track.py", *more, str(self.gpx), str(self.log)]):
            track.main()
        return out.getvalue()

    def test_reads_tracks(self):
        want = [(AT + 0.0, 50.0, 8.0), (AT + 10.0, 50.001, 8.0)]
        points = [(10, 50.001, 8.0), (0, 50.0, 8.0)]
        for how in ({}, {"zone": timezone(timedelta(hours=1))}, {"space": ""}, {"form": " {} "}):
            self.gpx.write_text(gpx(points, **how).replace("+00:00", "Z"))
            self.assertEqual(track.track(str(self.gpx)), want)
        for bad in (gpx(points[:1]), gpx(points).replace("+00:00", ""), gpx(points).replace("trkpt", "wpt")):
            self.gpx.write_text(bad)
            self.assertRaises(SystemExit, track.track, str(self.gpx))
        self.assertEqual([track.where(want, AT + t) for t in (-1, 11)], [None, None])
        self.assertAlmostEqual(track.where(want, AT + 5)[0], 50.0005)
        self.assertIsNone(track.where([(0, 50, 8), (track.GAP_S + 1, 50.001, 8)], 5))
        self.assertEqual(track.where([(0, 50, 8), (track.GAP_S + 1, 50, 8)], 5), (50, 8))     # a pause

    def test_compares(self):
        lat, lon = (self.one.lat + self.other.lat) / 2, (self.one.lon + self.other.lon) / 2
        points = [(t, lat, lon) for t in range(0, 1001, 10)] + [(t, lat + 0.01, lon) for t in range(2000, 3001, 10)]
        weak = {"earfcn": 3050, "pci": self.pci, "snr": -11.0}
        said = self.run_it(points, [
            self.seen(100, self.cell(self.one), weak), self.seen(200, self.cell(self.one)), self.seen(300, weak), self.seen(400), self.seen(500, {**self.cell(self.one), "missing": True}),
            self.seen(600, self.cell(self.one, cell_id=2**28 - 1)), self.seen(700, self.cell(self.one), unsure=100), self.seen(800, self.cell(self.one), timestamp=None), self.seen(995, self.cell(self.one)),
            self.seen(-5000, self.cell(self.one)), self.seen(9000, self.cell(self.one))], "--each")
        self.assertIn("9 observations on the way, 2 with a position", said)
        for n, why in ((1, "no message read"), (2, "no cell heard"), (1, "the stations read are not in the data"), (1, "its time is not known well enough"), (1, "its time is not known"),
                       (1, "the track has a gap there")):
            self.assertRegex(said, f"(?m)^  {n} without: {why}$")
        (_, alone, with_other), (_, same, same_too) = [list(map(int, re.findall(r"(\d+) m", line)))[:3] for line in said.splitlines()[1:3]]
        half = locate.distance(self.one.lat, self.one.lon, lat, lon)
        self.assertAlmostEqual(alone, half, delta=1)
        self.assertLess(with_other, alone - 10)
        self.assertEqual((same, same_too), (alone, alone))
        self.assertRegex(said, r"standing or on foot \(under 7 km/h\) +2 ")
        self.assertRegex(said, r"others helped +1 ")
        self.assertRegex(said, r"262-01: 2 cells, 1 stations known, \d with the number")

    def test_times(self):
        """Two stations that send at the same moment but for 40 us, passed by: what is left are these 40 us, wherever the Pico is"""
        points = [(t, self.one.lat + t * 1e-6, self.one.lon + t * 2e-6) for t in range(0, 3001, 10)]
        seen = []
        for t in range(100, 2900, 300):
            here = track.where([(AT + a, b, c) for a, b, c in points], AT + t + 10)
            way = [locate.distance(s.lat, s.lon, *here) / track.M_PER_US for s in (self.one, self.other)]
            seen.append(self.seen(t, self.cell(self.one, after_us=0.0), self.cell(self.other, pci=498, after_us=(way[1] - way[0] + 40.3) % 5000), {"earfcn": 3050, "pci": 3, "after_us": 7.0},
                                  self.cell(self.other, pci=498, earfcn=2850, after_us=1234.0)))
        said = self.run_it(points, seen)
        self.assertRegex(said, r"S1 and S2 +10 times .* later - way +[+-]40\.3 us, half within +0\.0 us")
        self.assertIn("within 1 us 0 %, within 3 us 0 % of 10 times", said)
        self.assertEqual(len(re.findall(" and S", said)), 1)
        self.assertIn("never two stations", self.run_it(points, [self.seen(100, self.cell(self.one, after_us=0.0))]))

    def test_tells_no_places(self):
        """What it prints may be shown to others"""
        said = self.run_it([(t, self.one.lat, self.one.lon) for t in range(0, 1000, 10)], [self.seen(100, self.cell(self.one), {"earfcn": 3050, "pci": self.pci})], "--each")
        for secret in (f"{self.one.lat:.2f}", f"{self.one.lon:.2f}", str(self.one.number), str(self.one.number * 256 + 1), "499", str(AT)[:6], "bicycle"):
            self.assertNotIn(secret, said)

    def test_another_day(self):
        self.assertRaisesRegex(SystemExit, "no observation", self.run_it, [(0, 50, 8), (10, 50, 8)], [self.seen(5000, self.cell(self.one))])


if __name__ == "__main__":
    unittest.main()
