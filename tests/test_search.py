# SPDX-License-Identifier: AGPL-3.0-or-later
"""The search on made-up signals, and whole scans with a pretend chip."""

import array
import contextlib
import io
import json
import lzma
import random
import re
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from pi5scan import __main__ as cli
from pi5scan import driver, fwpatch, operators, wifi


def generate(path, lo, fs, snaps, noise, ppb, seed, *cells, samples=16000):
    subprocess.run([str(cli.BUILD / "lte_gen"), str(path), str(lo), str(fs), str(samples), str(snaps), str(noise), str(ppb),
                    str(seed), *cells], check=True)


# Subframes 5 by srsRAN, with echoes, 3 kHz offset and noise: see data/README.md. The cells do not exist: test network codes.
RECORDINGS = {
    "fdd-20MHz-4ports": ("397:fdd:100:4", ["999-01"], 101, 0x1234501),
    "fdd-10MHz-2ports-spread": ("87:fdd:50:2", ["999-70", "001-01"], 65000, 0xABCDE02),
    "fdd-3MHz-1port": ("11:fdd:15:1", ["001-001"], 7, 3),
    "tdd-20MHz-2ports-1C": ("201:tdd:100:2", ["999-99"], 4660, 0xFFFFFFF),
}


def recording(name) -> bytes:
    """As the chip gives it: 16 bits."""
    raw = lzma.decompress((Path(__file__).parent / "data" / f"{name}.xz").read_bytes())
    return array.array("h", array.array("b", raw)).tobytes()


class Identity(unittest.TestCase):
    """Operator, area and cell identity (lte_sib1)."""

    @classmethod
    def setUpClass(cls):
        cli.build("lte_sib1")

    def decode(self, snapshots, cell, offset=3000, rate=20e6):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "s.bin"
            cli.write_snapshots(path, 2650, rate, snapshots)
            r = subprocess.run([str(cli.BUILD / "lte_sib1"), str(path), f"2650000:{offset}:{cell}:2:0"], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        return [json.loads(line) for line in r.stdout.splitlines()], r.stderr

    def test_recordings(self):
        for name, (cell, plmn, tac, cell_id) in RECORDINGS.items():
            with self.subTest(name):
                found, _ = self.decode([recording(name)], cell)
                self.assertEqual([(c["plmn"], c["tac"], c["cell_id"]) for c in found], [(plmn, tac, cell_id)])

    def test_wrong_offset_and_rate(self):
        """The search knows the offset only roughly, and nobody the chip's exact sample rate."""
        for name in ("fdd-20MHz-4ports", "tdd-20MHz-2ports-1C"):
            for offset, rate in ((-3500, 20e6), (9500, 20e6), (2000, 19.9e6), (4000, 20.1e6), (3000, 20.002e6)):
                with self.subTest(name, offset=offset, rate=rate):
                    found, log = self.decode([recording(name)], RECORDINGS[name][0], offset, rate)
                    self.assertEqual([c["plmn"] for c in found], [RECORDINGS[name][1]])
                    measured = re.search(r"offset (\S+) Hz, sample rate (\S+) %", log)
                    self.assertAlmostEqual(float(measured[1]), 3000, delta=100)
                    self.assertAlmostEqual(rate * (1 + float(measured[2]) / 100), 20e6, delta=1000)

    def test_several_weak_ones(self):
        """5 dB below the noise: not to be read one by one, only when added up."""
        clean, rng, noisy = array.array("h", recording("fdd-20MHz-4ports")), random.Random(1), []
        for _ in range(12):
            noisy.append(array.array("h", (int(4 * x + rng.gauss(0, 60)) for x in clean)).tobytes())
        self.assertEqual([n for n in noisy[:3] if self.decode([n], "397:fdd:100:4")[0]], [])
        found, log = self.decode(noisy, "397:fdd:100:4")
        self.assertEqual([c["plmn"] for c in found], [["999-01"]])
        self.assertIn("SIB1 from several", log)

    def test_another_cell_reads_nothing(self):
        for cell in ("398:fdd:100:4", "397:tdd:100:4", "397:fdd:50:4"):
            found = self.decode([recording("fdd-20MHz-4ports")] * 2, cell)[0]
            self.assertEqual([c for c in found if set(c) != {"khz", "pci", "clear"}], [])      # at most: heard, but no message

    def test_operator_names(self):
        self.assertEqual(operators.name(["262-02"]), "Vodafone")
        self.assertEqual(operators.name(["262-03", "262-07"]), "O2")
        self.assertEqual(operators.name(["999-70", "262-01"]), "999-70, Telekom")


class Search(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cli.build("lte_search", "lte_gen")

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.path = Path(tmp.name) / "s.bin"

    def find(self, lo, *options, snaps=40, near=None):
        """Over the whole tuning, or 2 MHz around a frequency (faster)."""
        a, b = (near - 1000, near + 1000) if near else (lo * 1000 - 8000, lo * 1000 + 8000)
        found = cli.search(self.path, {"from_khz": a, "to_khz": b}, snaps, "--jobs", "2", *options)
        return {(c["khz"], c["pci"], c["duplex"], c.get("prb"), c.get("ports")) for c in found}, found

    def test_widths_and_ports(self):
        """Every width, 1, 2 and 4 ports; the crystal 20 ppm off to either side."""
        cases = [(6, 1, 11), (15, 2, 150), (25, 4, 301), (50, 1, 418), (75, 2, 502), (100, 4, 77)]
        for i, (prb, ports, pci) in enumerate(cases):
            with self.subTest(prb=prb, ports=ports):
                generate(self.path, 2655, fwpatch.sample_rate(9, 2655), 150, 30, (-18000, 18000)[i % 2], i + 1,
                         f"{2650300 + 1700 * i}:{pci}:{prb}:{ports}:fdd:100:{17 * i}")
                self.assertEqual(self.find(2655, near=2650300 + 1700 * i)[0], {(2650300 + 1700 * i, pci, "FDD", prb, ports)})

    def test_tdd(self):
        generate(self.path, 2589, fwpatch.sample_rate(10, 2589), 150, 40, 5000, 3, "2585000:201:100:2:tdd:150:100")
        self.assertEqual(self.find(2589, near=2585000)[0], {(2585000, 201, "TDD", 100, 2)})

    def test_low_band_40(self):
        """Below the chip's normal range the sample rate is lower than nominal."""
        fs = fwpatch.sample_rate(5, 2308)
        self.assertLess(fs, 19.2e6)
        generate(self.path, 2308, fs, 150, 40, -3000, 4, "2312300:333:100:2:tdd:150:9")
        self.assertEqual(self.find(2308, near=2312300)[0], {(2312300, 333, "TDD", 100, 2)})

    def test_noise_gives_no_cell(self):
        generate(self.path, 2641, fwpatch.sample_rate(8, 2641), 150, 200, 0, 5)
        self.assertEqual(self.find(2641)[1], [])

    def test_two_cells_on_one_frequency(self):
        generate(self.path, 2655, fwpatch.sample_rate(9, 2655), 150, 20, 2000, 6, "2655000:30:50:2:fdd:100:1", "2655000:151:50:2:fdd:90:1")
        self.assertEqual({k[:2] for k in self.find(2655, near=2655000)[0]}, {(2655000, 30), (2655000, 151)})

    def test_known_crystal(self):
        generate(self.path, 2655, fwpatch.sample_rate(9, 2655), 40, 40, 30000, 7, "2655000:30:50:2:fdd:100:1")
        found, cells = self.find(2655, "--ppb", "30000")
        self.assertEqual({k[:2] for k in found}, {(2655000, 30)})
        self.assertAlmostEqual(cells[0]["offset_hz"], 2655e6 * 30e-6, delta=300)


_random = random.Random(1)
NOISE = array.array("h", (int(_random.gauss(0, 12)) for _ in range(80000))).tobytes()


class PretendRadio:
    """wifi.Radio, but the chip hears lte_gen's cells, on the frequency and at the rate the patched table gives it. With the
    long captures' firmware: srsRAN's recordings of the same two cells. Their 3 kHz offset is 1132 ppb of the crystal."""
    air = ("2650000:397:100:4:fdd:150:512", "2630000:87:50:2:fdd:100:3")
    long = {2650000: "fdd-20MHz-4ports", 2630000: "fdd-10MHz-2ports-spread"}
    other_rate = long_fails = False
    deaf = None     # a channel whose long captures hold only noise

    def __init__(self, _say):
        pass

    def __enter__(self):
        self.tmp = tempfile.TemporaryDirectory()
        return self

    def load(self, image):
        radio, tmp = self, self.tmp
        rows = {r[0]: r for r in fwpatch.rows(image)}
        self.table = {channel: r[1] for channel, r in rows.items()}
        if image != fwpatch.patch(cli.FIRMWARE.read_bytes(), {c: m for c, m in self.table.items() if 2500 < m < 3000 and c < 12}):
            return self.long_chip(rows)

        class Chip:
            def tune(self, channel):
                lo = radio.table[channel]
                near = [c for c in radio.air if abs(int(c.split(":")[0]) - 1000 * lo) < 19000]
                generate(Path(tmp.name) / "air", lo, fwpatch.sample_rate(channel, lo, radio.other_rate), 160, 40, 1132, channel, *near)
                self.data, self.at = (Path(tmp.name) / "air").read_bytes()[cli.HEADER.size:], 0

            def snapshot(self, channel, us):
                assert us == 800
                self.at += 1
                if self.at % 50 == 7:
                    raise driver.DriverError("now and then a capture fails")
                return self.data[64000 * self.at:64000 * (self.at + 1)][:64000 - 4 * (self.at % 3)]
        return Chip()

    def long_chip(self, rows):
        radio = self

        class Chip:
            def tune(self, channel):
                self.khz = round((rows[channel][5] << 16 | rows[channel][6]) / 2**18 * 37400 / 3)
                self.channel = channel

            def snapshot(self, _channel, us):
                assert us == 2000
                if radio.long_fails:
                    raise driver.DriverError("refused")
                if self.channel == radio.deaf:
                    return NOISE
                return recording(radio.long[self.khz])
        return Chip()

    def __exit__(self, *_):
        self.tmp.cleanup()


@unittest.skipUnless(cli.FIRMWARE.exists(), "needs the firmware")
class Scan(unittest.TestCase):
    def scan(self, *args, radio=PretendRadio):
        out, err = io.StringIO(), io.StringIO()
        with mock.patch.object(wifi, "Radio", radio), mock.patch("sys.argv", ["pi5-lte-scan", *args]), \
                contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            cli.main()
        return out.getvalue(), err.getvalue()

    def test_band_7(self):
        with tempfile.TemporaryDirectory() as tmp:
            out, _ = self.scan("scan", "--json", "--neighbours", "1", "--long-snapshots", "3", "--keep", tmp + "/keep")
            cells = [json.loads(line) for line in out.splitlines()]
            self.assertEqual([(c["khz"], c["pci"], c["prb"], c["ports"], c["earfcn"]) for c in cells],
                             [(2630000, 87, 50, 2, 2850), (2650000, 397, 100, 4, 3050)])
            self.assertEqual([(c["plmn"], c["tac"], c["cell_id"]) for c in cells],
                             [(["999-70", "001-01"], 65000, 0xABCDE02), (["999-01"], 101, 0x1234501)])
            table, log = self.scan("analyse", tmp + "/keep", "--locate")
            shared, _ = self.scan("analyse", tmp + "/keep", "--at", "50,10")
        self.assertRegex(table, r"2650\.0 +7 +3050 +397 FDD +20 MHz +4 .* 999-01 +101 +74565/1\n")
        self.assertIn("base stations not in the files: 2\nno position", log)
        self.assertRegex(shared, r"2650\.0 .* 999-01 +\(hidden\)\n")
        self.assertNotIn("74565", shared)

    def test_deaf_channel(self):
        """A cell missing in its long recording is read on another channel; 'inspect' shows what was wrong."""
        with tempfile.TemporaryDirectory() as tmp:
            out, err = self.scan("scan", "--json", "--long-snapshots", "3", "--keep", tmp + "/keep", radio=type("R", (PretendRadio,), {"deaf": 10}))
            table, _ = self.scan("inspect", tmp + "/keep")
        self.assertEqual({c["khz"]: c.get("plmn") for c in map(json.loads, out.splitlines())}, {2630000: ["999-70", "001-01"], 2650000: ["999-01"]})
        self.assertRegex(err, r"2630\.0 MHz: 3 long snapshots in .* channel 10,(?s:.*)no SIB1(?s:.*)2630\.0 MHz: 3 long snapshots in .* channel 11,")
        self.assertRegex(table, r"2650\.0 +11 +2\.0 ms .* yes \(")
        self.assertRegex(table, r"2630\.0 +10 +2\.0 ms .* no \(")
        self.assertRegex(table, r"2630\.0 +11 +2\.0 ms .* yes \(")

    def test_long_captures_fail(self):
        """The cells still show."""
        out, err = self.scan("scan", "--long-snapshots", "3", radio=type("R", (PretendRadio,), {"long_fails": True}))
        self.assertRegex(out, r"2650\.0 +7 +3050 +397 FDD +20 MHz +4 .* -\n")
        self.assertIn("no operator names: captures keep failing", err)

    def test_chip_with_another_sample_rate(self):
        """The scan still finds the cells and says so."""
        out, err = self.scan("scan", "--json", "--no-names", radio=type("R", (PretendRadio,), {"other_rate": True}))
        self.assertEqual({json.loads(line)["pci"] for line in out.splitlines()}, {87, 397})
        self.assertIn("NOTE: cells appear only with another sample rate", err)


if __name__ == "__main__":
    unittest.main()
