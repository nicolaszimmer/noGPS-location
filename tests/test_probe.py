# SPDX-License-Identifier: AGPL-3.0-or-later
"""The measurement on the small chip, with a pretended one: its clock, its format, its short memory, and LTE cells on the air."""
import array
import contextlib
import ctypes
import io
import json
import math
import random
import shutil
import struct
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from pi5scan import __main__ as cli
from pi5scan import bands, bcm43430, driver, probe, wifi

RATE = 20.4     # MS/s
FAST = 9e-6     # the crystal's error: clock and oscillator run fast alike
AIR_US = 10000


class PretendChip:
    """Its clock runs with the calls. On the air: two cells of lte_gen, 10 ms that repeat, once per tuning."""
    now, clock_runs, TIMES, AHEAD = 5e6, True, bcm43430.TIMES, 3500

    def __init__(self, tunings):
        self.tunings, self.air, self.span, self.deaf = tunings, {}, (0, 0), False

    def version(self):
        return "wl0: 7.45.98.120 (WLTEST)"

    def tune(self, channel):
        self.channel, self.deaf = channel, False
        self.fast = FAST + (1.2e-6 if self.tunings[channel] == 2628 else 0)      # the board gets warmer or colder
        with tempfile.TemporaryDirectory() as tmp:
            path, lo = Path(tmp) / "air.bin", self.tunings[channel]
            subprocess.run([str(cli.BUILD / "lte_gen"), str(path), str(lo), str(RATE * 1e6), str(int(AIR_US * RATE)), "1", "1", str(-self.fast * 1e9), "7",
                            "2650000:397:100:4:fdd:35:512", "2630000:87:50:2:fdd:25:3"], check=True)
            s = array.array("h", path.read_bytes()[32:])
        # Far below the noise. The noise repeats every 10 ms as well, but the records begin elsewhere each time
        rng = random.Random(channel)
        self.air = s
        self.noise = array.array("h", (int(rng.gauss(0, 60)) for _ in range(300000)))

    def set(self, name, value):
        assert (name, value) == ("phy_deaf", 1)
        self.deaf = True

    def look(self, what, first, count):
        if what == 1:
            assert (first, count) == (bcm43430.TIMES, 2)
            return tuple(int(t) for t in self.span)
        assert what == 3
        return tuple(int(i == probe.LOCKED) for i in range(first, first + count))

    def record(self, words, select, first=0, count=None, begin=0):
        assert words <= probe.MEMORY and (not begin or 0 < begin - self.now < 20000), (begin, self.now)
        PretendChip.now = begin + self.now % 1 if begin else self.now + 2000.37
        self.span = (self.now, self.now + words / RATE) if self.clock_runs else (7, 7)
        count = words if count is None else count
        if not self.air or count < 3:
            return struct.pack("<I", 0x84000000) * count
        at, size = 2 * int(self.now / (1 + self.fast) % AIR_US * RATE), 2 * count
        air = self.air[at:at + size]
        air += self.air[:size - len(air)]
        k = random.randrange(len(self.noise) - size)
        v = [a + n & 0x1FFF for a, n in zip(air, self.noise[k:k + size])]
        return array.array("I", (0x84000000 | i << 13 | q for i, q in zip(v[::2], v[1::2]))).tobytes()


class PretendRadio:
    def __init__(self, say, chip, alone):
        assert chip is wifi.SMALL and alone

    def __enter__(self):
        return self

    def __exit__(self, *_):
        pass

    def load(self, image):
        return PretendChip({row[0]: row[1] for row in bcm43430.rows(image)})


@unittest.skipUnless(probe.FIRMWARE.exists(), "needs the small chip's firmware")
class Probe(unittest.TestCase):
    def setUp(self):
        PretendChip.now, PretendChip.clock_runs = 5e6, True
        random.seed(1)
        clock = lambda: PretendChip.now / 1e6       # noqa: E731
        for patch in (mock.patch.object(wifi, "Radio", PretendRadio), mock.patch.object(probe.time, "sleep"),
                      mock.patch.object(probe.time, "monotonic", clock)):
            patch.start()
            self.addCleanup(patch.stop)

    def test_finds_the_cells(self):
        """Two of the band's five tunings, to be quick: one cell in each."""
        cli.build("lte_fold", "lte_gen")
        part = [t for t in bands.plan(bands.BANDS[7]) if t.lo_mhz in (2628, 2655)]
        said, out = [], io.StringIO()
        with tempfile.TemporaryDirectory() as tmp, mock.patch.object(probe, "RECORDS", 1045), mock.patch.object(bands, "plan", lambda _: [
                t._replace(from_khz=khz - 200, to_khz=khz + 200) for t, khz in zip(part, (2630000, 2650000))]):
            folder = Path(tmp)
            probe.measure(folder, said.append)
            (folder / "log.txt").write_text("\n".join(said) + "\n")
            self.assertEqual((folder / "2655.bin").stat().st_size, 32 + 4 * probe.MEMORY * probe.RECORDS)
            with contextlib.redirect_stdout(out):
                probe.report(folder, cli.BUILD / "lte_fold", said.append)
        text = out.getvalue()
        self.assertRegex(text, r"on channel 1: (20\.[34]\d ?\s*){4}")
        self.assertRegex(text, r"2655 MHz: locked, 1045 records")
        self.assertRegex(text, r"2628 MHz +\d+\.\d  yes, .* clock \+10\.[0123]\d ppm")      # 10.2, measured in steps of 0.15
        self.assertRegex(text, r"2655 MHz +\d+\.\d  yes, -\d+ dB against everything else, clock \+(8\.[89]|9\.[012])\d ppm, sample rate 20\.(39|40)\d MS/s +\(by the chip's clock 20\.[34]\d MS/s\)")
        self.assertIn("spectrum mirrored as on the Pi 5", text)
        self.assertRegex(text, r"\n  2630\.0 MHz  PCI  87  first sync signal [3-9]\d,")
        self.assertRegex(text, r"\n  2650\.0 MHz  PCI 397  first sync signal [3-9]\d,")     # with the other recording's clock: 17
        self.assertIn("\n2 cells found\n", text)

    def test_three_cells_in_step(self):
        """Cells of one station send their sync signals at the same moment on the same tones, and disturb each other alike in every record"""
        self.finds_in_step((397, 30.0), (120, 15.0), (251, 11.0))

    def test_two_cells_with_the_same_pss(self):
        """The same remainder by 3"""
        self.finds_in_step((397, 24.0), (100, 20.0), (251, 15.0))

    def finds_in_step(self, *cells):
        cli.build("lte_fold", "lte_air.so")
        rng, records = random.Random(4), 440
        noise = array.array("h", (int(rng.gauss(0, 42)) for _ in range(300000)))
        signed = lambda v: ((v & 0x1FFF) ^ 0x1000) - 0x1000     # noqa: E731
        with tempfile.TemporaryDirectory() as tmp:
            air = []
            for pci, level in cells:
                one = ctypes.CDLL(shutil.copy(cli.BUILD / "lte_air.so", f"{tmp}/{pci}.so"))     # each keeps its cell in global variables
                one.air_record.argtypes = [ctypes.c_double] * 4 + [ctypes.c_float] * 2 + [ctypes.c_int, ctypes.c_void_p]
                one.air_open(2650000, pci, 6, 2, 700, None, pci + 7)
                air.append((one, level))
            path, times, out = Path(tmp) / "r.bin", Path(tmp) / "t.bin", (ctypes.c_uint32 * probe.MEMORY)()
            begun = [50000 + k * 15000 + k * 237 % 5022 for k in range(records)]
            with open(path, "wb") as f:
                f.write(struct.pack("<8sIIdd", b"P5LTE2", probe.MEMORY, records, 2655e6, RATE * 1e6))
                for t in begun:
                    at = rng.randrange(len(noise) - 2 * probe.MEMORY)
                    i, q = noise[at:at + probe.MEMORY], noise[at + probe.MEMORY:at + 2 * probe.MEMORY]
                    for one, level in air:
                        one.air_record(t, 2655e6, RATE * 1e6, 0, level, 0, probe.MEMORY, out)
                        i = [a + signed(v >> 13) for a, v in zip(i, out)]
                        q = [a + signed(v) for a, v in zip(q, out)]
                    f.write(array.array("I", (0x84000000 | (a & 0x1FFF) << 13 | b & 0x1FFF for a, b in zip(i, q))).tobytes())
            times.write_bytes(struct.pack(f"<{records}I", *begun))
            found = subprocess.run([str(cli.BUILD / "lte_fold"), "--crystal", "0", "--rate", str(RATE * 1e6), str(path), str(times), "2650000", "2650000"],
                                   capture_output=True, text=True, check=True).stdout.splitlines()
        self.assertEqual({json.loads(line)["pci"] for line in found}, {pci for pci, _ in cells})

    def test_silent_without_lte(self):
        """Noise, a strong tone and a wandering zero point: nothing may look like a cell."""
        cli.build("lte_fold")
        rng, words = random.Random(3), []
        noise = [int(rng.gauss(0, 45)) for _ in range(200000)]
        tone = [int(150 * math.cos(0.7113 * k)) for k in range(200000)]
        for _ in range(200):
            a, b, z = rng.randrange(190000), rng.randrange(190000), rng.randrange(-30, 30)
            words.append(array.array("I", ((n + t + z & 0x1FFF) << 13 | m + t & 0x1FFF for n, m, t in zip(
                noise[a:a + 8192], noise[b:b + 8192], tone[b:b + 8192]))).tobytes())
        with tempfile.TemporaryDirectory() as tmp:
            path, times = Path(tmp) / "r.bin", Path(tmp) / "t.bin"
            path.write_bytes(struct.pack("<8sIIdd", b"P5LTE2", 8192, 200, 2655e6, 20.4e6) + b"".join(words))
            times.write_bytes(struct.pack("<200I", *(k * 15000 + k * 62 % 5022 for k in range(200))))
            tool = str(cli.BUILD / "lte_fold")
            first = json.loads(subprocess.run([tool, "--rate", "20400000", str(path), str(times)], capture_output=True, text=True, check=True).stdout)
            cells = subprocess.run([tool, "--crystal", "-9000", "--rate", "20400000", str(path), str(times), "2650000", "2654000"],
                                   capture_output=True, text=True, check=True).stdout.splitlines()
        self.assertLess(first["lte"], probe.FOUND)
        self.assertEqual([c for c in map(json.loads, cells) if c["pci"] >= 0], [])

    def test_the_crystal_tells_the_sample_rate(self):
        """Tones as a real Zero 2 W showed them, read at 20 MS/s instead of 20.4."""
        for lo, belongs in ((2628, 2618.0), (2650, 2655.4)):
            (true, near), = probe.harmonics({"lo_mhz": lo, "strongest": [(1234, 20), (round((belongs - lo) * 1000 * 20 / 20.4), 15)]})
            self.assertAlmostEqual(lo + true, belongs)
            self.assertAlmostEqual(20 * true / near, probe.SPEED, delta=0.01)

    def test_no_waiting_without_a_clock(self):
        PretendChip.clock_runs = False
        with tempfile.TemporaryDirectory() as tmp, self.assertRaisesRegex(driver.DriverError, "clock does not run"):
            probe.measure(Path(tmp), lambda _: None)

    def service(self, routes, measure=lambda folder, say: None):
        ran = []
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp) / "probe"
            folder.mkdir()
            with mock.patch.object(probe, "measure", measure), mock.patch.object(wifi, "default_interfaces", lambda: routes), \
                    mock.patch("subprocess.run", lambda cmd, **_: ran.append(cmd)), mock.patch("signal.signal"):
                with contextlib.suppress(SystemExit):
                    probe.run(folder, probe.measure)
            return ran, (folder / "log.txt").read_text()

    def test_reboot_only_without_network(self):
        self.assertEqual(self.service({"wlan0"})[0], [])
        ran, log = self.service(set())
        self.assertEqual(ran, [["systemctl", "reboot"]])
        self.assertIn("rebooting", log)

    def test_every_end_waits_for_the_network(self):
        def fails(_folder, _say):
            raise wifi.WifiError("the Wi-Fi chip did not start")

        def stopped(_folder, _say):
            raise SystemExit(143)
        self.assertIn("stopped: the Wi-Fi chip did not start", self.service({"wlan0"}, fails)[1])
        self.assertEqual(self.service(set(), stopped)[0], [["systemctl", "reboot"]])


if __name__ == "__main__":
    unittest.main()
