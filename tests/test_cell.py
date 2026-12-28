# SPDX-License-Identifier: AGPL-3.0-or-later
"""The test cell (cell.c): the same as an independent base station sends, and readable by our own receivers."""

import array
import ctypes
import json
import lzma
import subprocess
import tempfile
import unittest
from pathlib import Path

from pi5scan import __main__ as cli
from tests.test_pico_scan import PretendChip
from tests.test_search import generate

INT = ctypes.c_int
DATA = Path(__file__).parent / "data"
OURS = {"plmn": "001-01", "tac": 1, "cell_id": 257}


class Cell(ctypes.Structure):
    _fields_ = [(name, INT) for name in ("pci", "prb", "ports", "phich", "cfi", "cce", "level", "first", "blocks", "mcs", "column")] + [
        ("message", ctypes.c_uint8 * 277), ("bytes", INT)]


# How srsRAN's base station has sent these messages (tests/data/README.md)
SRSRAN = {
    "sib1-10MHz-2ports": ((397, 50, 2, 2, 2, 0, 8, 10, 6, 9, 2), "4066640204d20ddd50c85067324cf908a41d6945738767f37b07cad63f86e5d4ecc26aa99c"),
    "sib1-20MHz-4ports": ((88, 100, 4, 2, 1, 0, 8, 0, 5, 9, 2), "6666420615d58a005789c962aeca60744371ffed297558001f8119e47a6093000000000000"),
    "sib1-20MHz-4ports-busy": ((88, 100, 4, 2, 2, 8, 8, 0, 6, 9, 2), "6666420615d58a005789c962aeca60744371ffed297558001f8119e47a6093000000000000"),
}


class Same(unittest.TestCase):
    """Subframe 5 against srsRAN's, every place of every antenna: the control region, the data, and the pilots and sync signals as far as its files have them. It sends the
    sync signals from all antennas, we from the first: that is up to the cell."""

    def test_as_srsran(self):
        lib = ctypes.CDLL(str(cli.BUILD / "cell.so"))
        out = (ctypes.c_float * (2 * 14 * 1200))()
        for name, (how, message) in SRSRAN.items():
            with self.subTest(name):
                theirs, cell = array.array("b", lzma.decompress((DATA / f"{name}.xz").read_bytes())), Cell(*how)
                cell.message[:], cell.bytes = bytes.fromhex(message).ljust(277, b"\0"), len(message) // 2
                tones, compared, wrong = 12 * cell.prb, 0, 0
                for k in range(4):
                    for port in range(cell.ports):
                        lib.cell_grid(ctypes.byref(cell), 2 * k, 5, port, out)
                        for symbol in range(14):
                            sync = range(tones - 72, tones + 72) if port and symbol in (5, 6) else ()
                            at = 2 * tones * (14 * (k * cell.ports + port) + symbol)
                            for i, (x, y) in enumerate(zip(theirs[at:at + 2 * tones], out[2400 * symbol:2400 * symbol + 2 * tones])):
                                if x and i not in sync:
                                    compared += 1
                                    wrong += abs(y) < 0.01 or (x > 0) != (y > 0)
                self.assertGreater(compared, 20000)
                self.assertEqual(wrong, 0)


class Read(unittest.TestCase):
    def pi5(self, path, cell):
        r = subprocess.run([str(cli.BUILD / "lte_sib1"), "--fs", "20e6", str(path), cell], capture_output=True, text=True, check=True)
        return [{k: (v[0] if k == "plmn" else v) for k, v in json.loads(line).items() if k in OURS or k == "barred"} for line in r.stdout.splitlines()]

    def test_by_the_pi5(self):
        with tempfile.TemporaryDirectory() as tmp:
            for kind, pci, prb, ports in (("test", 123, 6, 1), ("burst", 301, 15, 2), ("frozen", 7, 25, 1), ("test", 501, 75, 4), ("frozen", 88, 100, 4)):
                with self.subTest(kind, prb=prb, ports=ports):
                    path = Path(tmp) / "s.bin"
                    generate(path, 2650, 20e6, 60, 60, -800, 3, f"2650000:{pci}:{prb}:{ports}:{kind}:150:0", samples=40000)
                    self.assertEqual(self.pi5(path, f"2650000:-2100:{pci}:fdd:{prb}:{ports}:0:0"), [OURS | {"barred": True}])

    def test_by_the_pico(self):
        """All of the cell, only two bursts every 10 ms, and always the same two. A loop of 1.6 ms is found, but its message is never where it should be."""
        for burst, frozen, loop, prb, ports in ((False, False, 0, 50, 2), (True, False, 0, 25, 1), (False, True, 0, 50, 1), (False, True, 0, 15, 2), (False, False, 1600, 50, 1)):
            with self.subTest(burst=burst, frozen=frozen, loop=loop, prb=prb):
                for seed in (1, 2, 3):              # a cell of 1.4 MHz is read four times of five
                    chip = PretendChip([(2650000, 123, 70.0)], seed=seed)
                    air = chip.air[0][0]
                    air.air_open(2650000, 123, prb, ports, 700, None, 5)
                    air.air_test_cell.argtypes, air.air_test_cell.restype = [ctypes.c_bool, ctypes.c_bool, ctypes.c_double], ctypes.c_bool
                    self.assertTrue(air.air_test_cell(burst, frozen, loop))
                    chip.scan.scan_who.restype = ctypes.c_char_p
                    self.assertIsNone(chip.start())
                    self.assertIsNone(chip.scan.scan_who(2650000, 123))
                    said = [s for s in chip.said if "message" in s]
                    self.assertEqual([s["pci"] for s in said], [123])
                    if loop or "plmn" in said[0]:
                        break
                self.assertEqual({k: said[0].get(k) for k in OURS}, dict.fromkeys(OURS) if loop else OURS)


if __name__ == "__main__":
    unittest.main()
