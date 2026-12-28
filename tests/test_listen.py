# SPDX-License-Identifier: AGPL-3.0-or-later
"""A cell's own messages on the small chip: from the pretended chip's records to operator and identity."""
import collections
import contextlib
import ctypes
import io
import json
import lzma
import math
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from pi5scan import __main__ as cli
from pi5scan import bcm43430, listen, probe, wifi

RATE = 20.4             # MS/s
FAST = -7e-6            # the crystal's error: clock, oscillator and samples alike
OFFSET = 1500           # Hz, the oscillator beside that: seen on a real chip
WARMS_UP = 1e-6         # so much slower does the clock get, mostly within the first 15 s
PAUSE = 10e6            # us that a search on the small computer takes
CELL = (2650000, 397)   # of the network 999-01, which does not exist


class Air:
    """What the chip hears: lte_gen's cell with srsRAN's SIB1, far below the noise. The clock runs with the calls."""

    def __init__(self, first_frame=700, cell=9.0, noise=60.0, sib1=True):
        cli.build("lte_air.so")
        self.lib, self.level = ctypes.CDLL(str(cli.BUILD / "lte_air.so")), (cell, noise)
        self.sib1 = lzma.decompress((Path(__file__).parent / "data/sib1-10MHz-2ports.xz").read_bytes())
        self.lib.air_open(*CELL, 50, 2, first_frame, self.sib1 if sib1 else None, 5)
        self.lib.air_record.argtypes = [ctypes.c_double] * 4 + [ctypes.c_float] * 2 + [ctypes.c_int, ctypes.c_void_p]
        self.now, self.records, self.late = 5e6, 0, 0

    def words(self, at: float, lo_mhz: float, count: int) -> bytes:
        """at: the chip's clock. Its microseconds are shorter than real ones if its crystal is fast."""
        t = max(0, at - 5e6)
        slower = WARMS_UP * (1 - math.exp(-t / 15e6))
        real = at / (1 + FAST) + WARMS_UP * (t - 15e6 * (1 - math.exp(-t / 15e6)))
        out = ctypes.create_string_buffer(4 * count)
        self.lib.air_record(real, lo_mhz * 1e6 + OFFSET, RATE * 1e6, (slower - FAST) * 1e9, *self.level, count, out)
        return out.raw


class Chip:
    TIMES, AHEAD = bcm43430.TIMES, 3500

    def __init__(self, air, tunings):
        self.air, self.tunings, self.span = air, tunings, (0, 0)

    def tune(self, channel):
        self.lo = self.tunings[channel]

    def set(self, name, value):
        assert (name, value) == ("phy_deaf", 1)

    def look(self, what, first, count):
        assert (what, first, count) == (1, bcm43430.TIMES, 2)
        return self.span

    def record(self, words, select, first=0, count=None, begin=0):
        a, count = self.air, words if count is None else count
        a.now += 900                    # the call itself
        if begin:
            a.late += begin <= a.now    # the real chip begins at once then
        at = max(a.now, begin) + 0.4
        self.span = (int(at), int(at + words / RATE))
        a.now = at + words / RATE + 14000 * count / probe.MEMORY
        a.records += 1
        return a.words(at, self.lo, count)


class Listen(unittest.TestCase):
    def run_all(self, air, cells, each=12):
        radio = mock.MagicMock()
        radio.__enter__.return_value.load = lambda image: Chip(air, {row[0]: row[1] for row in bcm43430.rows(image)})
        said, out, real = [], io.StringIO(), listen.fold

        def fold(*args):
            air.now += PAUSE
            return real(*args)
        with (tempfile.TemporaryDirectory() as tmp, mock.patch.object(wifi, "Radio", lambda *a, **k: radio),
              mock.patch.object(listen.time, "sleep"), mock.patch.object(listen.time, "monotonic", lambda: air.now / 1e6),
              mock.patch.object(listen, "EACH", each), mock.patch.object(listen, "MIB", 5), mock.patch.object(listen, "FIND", 528), mock.patch.object(listen, "AGAIN", 396),
              mock.patch.object(listen, "fold", fold),
              mock.patch.object(listen, "RECORDS", 8 * (4 * each + 5))):
            folder = Path(tmp)
            listen.measure(folder, cells, cli.BUILD / "lte_fold", said.append)
            (folder / "log.txt").write_text("\n".join(said) + "\n")
            with contextlib.redirect_stdout(out):
                listen.report(folder, cli.BUILD / "lte_stack", False)
                shown = out.tell()
                listen.report(folder, cli.BUILD / "lte_stack", True)
            results = json.loads((folder / "results.json").read_text())["cells"]
        return results, out.getvalue()[:shown], out.getvalue()[shown:]

    @unittest.skipUnless(probe.FIRMWARE.exists(), "needs the small chip's firmware")
    def test_cell_without_sib1(self):
        """Seen in a real network: a clear MIB, and nothing where the SIB1 belongs"""
        cli.build("lte_fold", "lte_stack")
        text = self.run_all(Air(cell=40.0, sib1=False), [CELL])[1]
        self.assertIn("its MIB: 10 MHz wide, sent from 2 antennas", text)
        self.assertIn("no SIB1 in this recording", text)

    @unittest.skipUnless(probe.FIRMWARE.exists(), "needs the small chip's firmware")
    def test_operator_and_identity(self):
        """16 dB below the noise. The first frame's number is far from any in the recordings, and one cell asked for is not there."""
        cli.build("lte_fold", "lte_stack")
        air = Air()
        results, text, shown = self.run_all(air, [CELL, (2650000, 400)])
        self.assertEqual([c["found"] for c in results], [True, False])
        self.assertEqual((results[0]["missed"], air.late, results[0]["again"]), (0, 0, True))
        self.assertGreater(abs(results[0]["moved_us"]), 3)
        self.assertAlmostEqual(results[0]["slow_ppb"], (FAST - WARMS_UP) * 1e9, delta=300)       # warm by the second search
        self.assertRegex(text, r"PCI 397\n  424 records on top of each other, 0 came too late; .* -1[5678] dB")
        self.assertRegex(text, r"its frames [+-]\d\d?\.\d us from")
        self.assertIn("its MIB: 10 MHz wide, sent from 2 antennas", text)
        self.assertIn("its operator: 999-01 (999-01), band 7", text)
        self.assertIn("PCI 400\n  not found again", text)
        for secret in ("1234", str(56789 * 256 + 12)):
            self.assertNotIn(secret, text)
            self.assertIn(secret, shown)

    def test_every_piece_as_often(self):
        """Whatever the calls take: all pieces of all frames get their share, and none is asked for too late."""
        now, counts, taken = 1e6, collections.Counter(), {"mib": listen.MIB, **dict.fromkeys("abcd", listen.EACH)}
        for k in range(listen.RECORDS):
            at, frame, piece = listen.choose(now, 123456.7, 10000.05, counts)
            self.assertGreaterEqual(at, now)
            self.assertAlmostEqual((at - 123456.7) % 10000.05 - 1000 * listen.PIECES[piece][0], listen.PIECES[piece][1] % 10000 if
                                   piece == "mib" else listen.PIECES[piece][1], delta=0.1)
            counts[frame % 8, piece] += 1
            now = at + 15000 + 97 * (k % 13)
        self.assertEqual(len(counts), 40)
        for (_, piece), n in counts.items():
            self.assertAlmostEqual(n, taken[piece], delta=4)

    def test_cells_as_typed(self):
        self.assertEqual(listen.parse("2650000:397,2630000:0"), [(2650000, 397), (2630000, 0)])
        for wrong in ("2650:397", "2650000", "2650000:504", "x"):
            with self.assertRaises(SystemExit):
                listen.parse(wrong)
