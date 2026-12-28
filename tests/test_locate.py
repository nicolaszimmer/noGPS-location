# SPDX-License-Identifier: AGPL-3.0-or-later
"""Position from base stations: the file format, the estimate, the files that come with the scanner."""
import argparse
import contextlib
import io
import json
import lzma
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from pi5scan import __main__ as cli
from pi5scan import locate
from research import build_cells

FRAME = (50.0, 10.0, 1.0, 1.5)
NETWORKS = ["999-01", "999-02", "999-003"]
STATIONS = [(0, 1000, 50.500, 10.500, 1), (0, 1001, 50.502, 10.503, 1), (1, 1000, 50.503, 10.498, 2), (0, 2**20 - 1, 50.9, 11.4, 6),
            (2, 0, 50.0, 10.0, 0), (1, 77, 50.504, 10.502, 1), (0, 77, 50.95, 11.45, 1)]


def cell(number, *plmn, sector=1):
    return {"plmn": list(plmn), "cell_id": number << 8 | sector}


class Files(unittest.TestCase):
    def test_find(self):
        s = locate.Stations(locate.pack(NETWORKS, FRAME, STATIONS))
        for net, number, lat, lon, cls in STATIONS:
            found = s.find(NETWORKS[net], number)
            self.assertLess(locate.distance(found.lat, found.lon, lat, lon), 1.0)
            self.assertEqual(found.reach, locate.REACH[cls])
        for network, number in (("999-01", 5), ("999-02", 1001), ("999-04", 1000), ("999-003", 1), ("999-003", 2**20 - 1)):
            self.assertIsNone(s.find(network, number))

    def test_refuses_other_files(self):
        data = locate.pack(NETWORKS, FRAME, STATIONS)
        for bad in (data[:-8], b"X" + data[1:], data + bytes(8)):
            with self.assertRaises(locate.LocateError):
                locate.Stations(bad)

    def test_shipped_files(self):
        """Complete, sorted, every station inside the country."""
        for country, code, least in (("DE", "262-01", 100000), ("AT", "232-01", 20000), ("CH", "228-01", 20000), ("GB", "234-30", 80000),
                                     ("US", "310-260", 600000)):
            with self.subTest(country):
                s = locate.load(code)
                self.assertGreater(len(s.keys), least)
                self.assertIn(code, s.networks)
                sample = list(s.keys[::max(1, len(s.keys) // 5000)])
                self.assertEqual(sample, sorted(sample))
                self.assertTrue(all(k & 7 < len(locate.REACH) and k >> 58 < len(s.networks) for k in sample))
        self.assertIsNone(locate.load("999-01"))


class Position(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.folder = Path(tmp.name)
        (self.folder / "XX.bin.xz").write_bytes(lzma.compress(locate.pack(NETWORKS, FRAME, STATIONS)))
        patch = mock.patch.dict(locate.COUNTRIES, {"999": "XX"})
        patch.start()
        self.addCleanup(patch.stop)

    def off(self, cells, lat, lon):
        fix, _ = locate.locate(cells, self.folder)
        return locate.distance(fix.lat, fix.lon, lat, lon)

    def test_your_own_file_first(self):
        """research/build_cells.py --newer writes it"""
        (self.folder / "own").mkdir()
        (self.folder / "own/XX.bin.xz").write_bytes(lzma.compress(locate.pack(NETWORKS, FRAME, STATIONS[:1])))
        self.assertEqual(len(locate.load("999-01", self.folder).keys), 1)
        (self.folder / "own/XX.bin.xz").unlink()
        self.assertEqual(len(locate.load("999-01", self.folder).keys), len(STATIONS))

    def test_two_sources(self):
        """Each cell's newer place; all of them if the station has moved"""
        here, near, far = (50.0, 8.0), (50.001, 8.0), (50.1, 8.0)
        self.assertEqual(build_cells.join({1: [here, here], 2: [here]}, {2: [near], 3: [near]}), [here, here, near, near])
        self.assertEqual(build_cells.join({1: [here], 2: [here]}, {2: [far]}), [far])
        self.assertEqual((build_cells.join({1: [here]}, {}), build_cells.join({}, {1: [near]})), ([here], [near]))

    def test_one_station(self):
        fix, unknown = locate.locate([cell(1000, "999-01"), cell(1000, "999-01", sector=2)], self.folder)
        self.assertLess(locate.distance(fix.lat, fix.lon, 50.5, 10.5), 1)
        self.assertEqual((len(fix.stations), fix.radius, unknown), (1, 430, []))

    def test_a_wrong_entry_does_not_pull(self):
        near = [cell(1000, "999-01"), cell(1001, "999-01"), cell(1000, "999-02"), cell(77, "999-02")]
        self.assertLess(self.off(near, 50.502, 10.501), 200)
        self.assertLess(self.off(near + [cell(77, "999-01")], 50.502, 10.501), 300)     # 80 km away

    def test_shared_cell(self):
        """Sent by two networks, known in both under the same number, but only one entry fits the rest."""
        self.assertLess(self.off([cell(1001, "999-01"), cell(77, "999-01", "999-02")], 50.503, 10.5025), 200)

    def test_nothing_known(self):
        self.assertEqual(locate.locate([cell(5, "999-01"), cell(5, "998-01"), {"pci": 3}], self.folder), (None, ["999-01 5", "998-01 5"]))
        self.assertEqual(locate.locate([], self.folder), (None, []))

    def output(self, cells, **options):
        out, args = io.StringIO(), argparse.Namespace(**{"json": False, "at": None, "locate": True} | options)
        with mock.patch.object(locate, "load", lambda network, folder, load=locate.load: load(network, self.folder)), \
                contextlib.redirect_stdout(out), contextlib.redirect_stderr(io.StringIO()):
            cli.show_position(cells, args)
        return out.getvalue()

    def test_output(self):
        cells = [cell(1000, "999-01")]
        self.assertIn("position: 50.5000, 10.5000 (68 % radius: 430 m), from 1 base station\n", self.output(cells))
        self.assertEqual(json.loads(self.output(cells, json=True))["position"], {"stations": 1, "radius_m": 430, "lat": 50.5, "lon": 10.5})
        self.assertEqual(self.output([]), "")

    def test_true_place_given_hides_the_position(self):
        for as_json in (False, True):
            text = self.output([cell(1000, "999-01")], at=(50.51, 10.5), json=as_json)
            self.assertIn("111", text)
            self.assertNotIn("50.5", text)
            self.assertNotIn("10.5", text)
