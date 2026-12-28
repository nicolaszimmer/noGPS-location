# SPDX-License-Identifier: AGPL-3.0-or-later
"""What a cell says of its neighbours: from its timetable over recordings aimed at the messages to the carriers they name."""
import array
import contextlib
import ctypes
import io
import json
import lzma
import random
import re
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from pi5scan import __main__ as cli
from pi5scan import bands, driver, neighbours

DATA = Path(__file__).parent / "data"
KHZ, PCI, PRB, PORTS = 2650000, 397, 50, 2
RATE = 20e6
GRID = PORTS * 14 * 12 * PRB * 2            # bytes of a subframe in the file
# After SIB1's four versions: every so many frames, in which one, in which subframe
SENT = ((16, 0, 0), (16, 0, 1), (32, 1, 3), (32, 1, 4), (64, 2, 6))
CARRIERS = [(300, 1, 2140000, 5, []), (6300, 20, 806000, 3, [71, 480]), (66986, 66, 2165000, 6, [])]


class Time:
    """time.monotonic and sleep of a computer that has nothing else to do."""

    def __init__(self):
        self.now = 1000.0

    def monotonic(self):
        self.now += 2e-6
        return self.now

    def sleep(self, seconds):
        self.now += seconds


class Chip:
    """Hears one cell. Its frames began long ago; between the request and the recording passes a time that is never the same."""

    def __init__(self, clock, *, noise=6.0, sent=SENT, late=0.0003, slow=0.0, seed=5, sleepy=False, sib1=True):
        cli.build("lte_air.so")
        self.clock, self.noise, self.late, self.slow, self.rng, self.requests = clock, noise, late, slow, random.Random(seed), 0
        self.last, self.sleepy = 0, sleepy
        self.lib = ctypes.CDLL(str(cli.BUILD / "lte_air.so"))
        self.grids = lzma.decompress((DATA / "system-10MHz-2ports.xz").read_bytes())
        self.lib.air_open(KHZ, PCI, PRB, PORTS, 0, self.grids if sib1 else None, seed)
        self.rest = [ctypes.create_string_buffer(self.grids[GRID * (4 + i):GRID * (5 + i)], GRID) for i in range(len(SENT))]
        for (period, frame, subframe), grid in zip(SENT, self.rest):
            if (period, frame, subframe) in sent:
                self.lib.air_sends(period, frame, subframe, grid)
        self.lib.air_record.argtypes = [ctypes.c_double] * 4 + [ctypes.c_float] * 2 + [ctypes.c_int, ctypes.c_void_p]

    def tune(self, channel):
        pass

    def request(self):
        """As on a real Pi 5: after 20 ms without one the connection sleeps, and waking it takes 3 ms."""
        if self.clock.now - self.last > 0.02:
            self.clock.now += 0.003
        self.clock.now += 0.0004
        self.last = self.clock.now

    def awake(self):
        if not self.sleepy:
            self.request()

    def snapshot(self, _channel, us):
        assert us == 2000
        self.requests += 1
        self.request()
        begin = self.clock.now + self.rng.uniform(0, self.late)
        n = int(us * RATE / 1e6)
        out = ctypes.create_string_buffer(4 * n)
        self.lib.air_record((begin - 990.0) * (1 + self.slow) * 1e6, KHZ * 1e3, RATE, 1132, 20.0, self.noise, n, out)
        self.clock.now = self.last = begin + 0.028
        if self.requests % 40 == 7:
            raise driver.DriverError("now and then a capture fails")
        words = array.array("I", out.raw)      # lte_gen's library speaks the small chip's words
        return array.array("h", (v for w in words for v in (((w >> 13 & 0x1FFF) ^ 0x1000) - 0x1000, ((w & 0x1FFF) ^ 0x1000) - 0x1000))).tobytes()


class Whole(unittest.TestCase):
    def listen(self, seconds=60, first=120, **chip):
        """What 'scan --neighbours' does on one frequency."""
        clock, said, err = Time(), {}, io.StringIO()
        air = Chip(clock, **chip)
        cell = {"khz": KHZ, "pci": PCI, "offset_hz": 3000, "duplex": "FDD", "prb": PRB, "ports": PORTS, "phich": [2, 0]}
        with tempfile.TemporaryDirectory() as tmp, mock.patch.object(neighbours, "time", clock), mock.patch.object(cli, "time", clock), \
                contextlib.redirect_stderr(err), mock.patch.object(cli.fwpatch, "sample_rate", lambda *_: RATE):
            folder, requested = Path(tmp), []
            snaps = cli.capture(air, 5, first, 2000, requested)
            cli.write_snapshots(folder / "a.bin", KHZ / 1000, RATE, snaps)
            (folder / "cells.json").write_text(json.dumps([{"khz": KHZ, "file": "a.bin", "channel": 5}]))
            found = cli.identify(folder, [cell], False)
            began = clock.now
            cli.capture_neighbours(air, 5, folder, found, requested, [cell], False, seconds)
            again = {k: v for k, v in cell.items() if k != "neighbours"}
            index = folder / "neighbours.json"
            for e in json.loads(index.read_text()) if index.exists() else []:
                cli.read_message(folder, e["file"], e["args"], [again])
        self.log = err.getvalue()
        self.assertEqual(again, cell)       # 'analyse' says the same later
        return cell, err.getvalue(), clock.now - began, air.requests - first

    def check(self, cell):
        self.assertEqual(cell["plmn"], ["999-01"])
        self.assertEqual(cell["neighbours"]["same_carrier"], [12, 345])
        self.assertEqual([(f["earfcn"], f["band"], f["khz"], f["priority"], f["cells"]) for f in cell["neighbours"]["carriers"]], CARRIERS)

    def test_whole(self):
        cell, log, seconds, requests = self.listen()
        self.assertEqual(cell["system_info"], {"window_ms": 10, "messages": [
            {"frames": 16, "sibs": [2, 3]}, {"frames": 32, "sibs": [5]}, {"frames": 64, "sibs": [4, 7]}]})
        self.check(cell)
        self.assertLessEqual(requests, 25)      # 10 and 9 places, each once; blind it would take hundreds
        self.assertLess(seconds, 12)
        late = re.findall(r"began ([-+.\d]+) to ([-+.\d]+) ms", log)
        self.assertTrue(late and all(abs(float(x)) < 0.4 for pair in late for x in pair), late)      # asleep it would be 3
        self.assertRegex(log, r"SIB 5 every 0\.32 s, in 10 places of 10 ms")

    def test_weak_and_the_clocks_drift(self):
        """5 dB above the noise at the pilots; this computer's crystal 50 ppm off, and up to a millisecond between request and recording."""
        self.check(self.listen(noise=30.0, slow=5e-5, late=0.001, seed=9)[0])

    def test_learns_from_late_recordings(self):
        """Should waking up not help: all are 3 ms late in the first pass, and in the second where they belong."""
        cell, log, _, _ = self.listen(sent=SENT[:4], sleepy=True)       # SIB4 is not sent: its places get all three passes
        self.assertEqual([f["earfcn"] for f in cell["neighbours"]["carriers"]], [c[0] for c in CARRIERS])
        late = [tuple(map(float, x)) for x in re.findall(r"began ([-+.\d]+) to ([-+.\d]+) ms", log)]
        self.assertEqual(len(late), 1 + 3)
        self.assertTrue(all(2.5 < x < 3.5 for x in late[0]), late)
        self.assertTrue(all(-0.6 < x < 0.6 for pair in late[2:] for x in pair), late)

    def test_never_sent(self):
        """The timetable has it, nobody sends it: every place gets its three chances, then that is said."""
        cell, log, _, requests = self.listen(sent=SENT[:2])
        self.assertNotIn("neighbours", cell)
        self.assertEqual(log.count("0 with a control message"), 8)      # 2 messages, 3 passes each, and once more from the files
        self.assertLessEqual(requests, 3 * 19 + 5)
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            cli.show_neighbours([cell])
        self.assertRegex(out.getvalue(), r"2650\.0 MHz, PCI 397: not read\n")

    def test_silent_cell(self):
        """Heard well, but no SIB1 where one should be: that is said. A weak one, or one heard a few times only, stays a "-"."""
        for count, noise, sib1, says in ((14, 6.0, False, "no SIB1"), (14, 60.0, False, "-"), (8, 6.0, False, "-"), (14, 6.0, True, "999-01")):
            with self.subTest(count=count, noise=noise, sib1=sib1), tempfile.TemporaryDirectory() as tmp, contextlib.redirect_stderr(io.StringIO()):
                clock = Time()
                air, snaps = Chip(clock, noise=noise, sib1=sib1, sent=()), []
                for i in range(count):          # each has a subframe 5 from begin to end
                    clock.now = 1000.0 + 0.01 * (3 * i) + 0.0042
                    air.last = clock.now
                    with contextlib.suppress(driver.DriverError):
                        snaps.append(air.snapshot(5, 2000))
                cli.build("lte_sib1")
                cli.write_snapshots(Path(tmp) / "a.bin", KHZ / 1000, RATE, snaps)
                (Path(tmp) / "cells.json").write_text(json.dumps([{"khz": KHZ, "file": "a.bin", "channel": 5}]))
                cell = {"khz": KHZ, "band": 7, "earfcn": 3050, "pci": PCI, "offset_hz": 3000, "duplex": "FDD", "prb": PRB, "ports": PORTS, "phich": [2, 0],
                        "signal_db": 0.0, "snr_db": 9.0, "seen": 5, "weak": 0}
                with mock.patch.object(cli.fwpatch, "sample_rate", lambda *_: RATE):
                    cli.identify(Path(tmp), [cell], False)
                out = io.StringIO()
                with contextlib.redirect_stdout(out):
                    cli.show([cell], mock.Mock(at=None, json=False, neighbours=0))
                self.assertRegex(out.getvalue(), rf"397 FDD .* 5  {re.escape(says)}")

    def test_a_plain_scan_only_mentions_it(self):
        cell = {"khz": KHZ, "band": 7, "earfcn": 3050, "pci": PCI, "duplex": "FDD", "signal_db": 0.0, "snr_db": 9.0, "seen": 5, "weak": 0,
                "system_info": {"window_ms": 10, "messages": [{"frames": 32, "sibs": [5]}]}}
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            cli.show([cell], mock.Mock(at=None, json=False, neighbours=0))
        self.assertIn("'scan --neighbours' reads that", out.getvalue())
        self.assertNotIn("not read", out.getvalue())

    def test_count_of_frames_not_heard(self):
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            cli.capture_neighbours(None, 5, Path("."), [{"khz": KHZ, "pci": PCI, "messages": [{"frames": 32, "sibs": [5]}], "frames": []}], [], [], False, 9)
        self.assertIn("the count of its frames was not heard", err.getvalue())

    def test_time_is_over(self):
        _, _, seconds, _ = self.listen(sent=SENT[:2], seconds=5)
        self.assertLess(seconds, 6)


class Named(ctypes.Structure):
    _fields_ = [("n", ctypes.c_int), ("pci", ctypes.c_short * 16)]


class Carrier(ctypes.Structure):
    _fields_ = [("earfcn", ctypes.c_int), ("prb", ctypes.c_int), ("priority", ctypes.c_int), ("cells", Named)]


class Info(ctypes.Structure):                   # dsp/scan.h
    _fields_ = [("sibs", ctypes.c_uint64), ("rest", ctypes.c_bool), ("own", Named), ("ncarriers", ctypes.c_int), ("carrier", Carrier * 16)]


class Entry(ctypes.Structure):
    _fields_ = [("period", ctypes.c_int), ("sibs", ctypes.c_uint64)]


class Sib1(ctypes.Structure):
    _fields_ = [("nplmn", ctypes.c_int), ("band", ctypes.c_int), ("plmn", ctypes.c_int * 18), ("tac", ctypes.c_uint), ("cell_id", ctypes.c_uint),
                ("barred", ctypes.c_bool), ("tdd", ctypes.c_bool), ("uplink", ctypes.c_int), ("window", ctypes.c_int), ("nsi", ctypes.c_int), ("si", Entry * 32)]


class Parts(unittest.TestCase):
    def test_messages(self):
        """Random valid ones, encoded by pycrate from 3GPP's own definition; see data/README.md."""
        cli.build("si.so")
        lib = ctypes.CDLL(str(cli.BUILD / "si.so"))
        for m in json.loads((DATA / "system-information.json").read_text()):
            data = bytes.fromhex(m["hex"])
            with self.subTest(m["hex"]):
                if "tac" in m:
                    s = Sib1()
                    self.assertEqual(lib.sib1_cell(data, len(data), ctypes.byref(s)), 0)
                    self.assertEqual((s.tac, s.cell_id, s.window, s.uplink), (m["tac"], m["cell_id"], m["window"], m["uplink"]))
                    self.assertEqual([[e.period, [b for b in range(64) if e.sibs >> b & 1]] for e in s.si[:s.nsi]], m["messages"])
                    continue
                i = Info()
                self.assertEqual(lib.si_read(data, len(data), ctypes.byref(i)), 0)
                self.assertEqual([b for b in range(64) if i.sibs >> b & 1], m["sibs"])
                self.assertEqual(i.own.pci[:i.own.n], m["own"])
                self.assertEqual([[c.earfcn, c.prb, c.priority, c.cells.pci[:c.cells.n]] for c in i.carrier[:i.ncarriers]], m["carriers"])
                for cut in range(len(data) - 1, 0, -7):     # cut short: refused or less of it, never a crash
                    lib.si_read(data[:cut], cut, ctypes.byref(i))

    def test_clock(self):
        """Frame 0 began 3.21 s after this computer's clock did; the count begins anew every 10.24 s."""
        seen = [(t, us, round((t + us * 1e-6 - 3.21) / 0.01) % 1024) for t, us in ((3.20, 10000), (13.4305, 9500), (50.0003, 9700), (90.0, 10000))]
        clock = neighbours.Clock([*seen, (60.0, 0, 77)])        # a wrong one among them
        self.assertEqual(clock.agree, 4)
        self.assertAlmostEqual(clock.zero % 10.24, 3.21, places=5)
        self.assertAlmostEqual(clock.next(100.0, 32, 1, 3), 3.21 + 0.32 * 303 + 0.013, places=5)
        self.assertAlmostEqual(clock.next(1.0, 32, 1, 3), 3.21 + 0.013 - 0.32 * 6, places=5)
        self.assertEqual(neighbours.Clock([]).agree, 0)

    def test_late_ones_move_the_clock(self):
        """Recordings that began 3 ms late: from then on they are requested 3 ms earlier, and it is known where they were."""
        m = neighbours.Message({"messages": [{"frames": 32, "sibs": [5]}], "window_ms": 10, "uplink": -1}, 0, neighbours.Clock([(5.0, 0, 0)] * 2))
        at, k = m.next(10.0)
        for i in list(m.all):
            m.took(i, 0, 0, b"")
        m.read({"control": [], "whole": [3, 4, 6, 7, 8, 9], "late_ms": [3.0, 3.1, 2.9, None, 3.0, 3.0, 3.0, 3.0, 3.0]})
        self.assertEqual(m.left, [0, 1, 2])
        self.assertEqual(m.started[:4], [2.5, 3.6, 4.4, 5.5])
        self.assertAlmostEqual(m.next(10.0)[0], at - 0.003)
        self.assertEqual(m.next(10.0)[1], k)

    def test_everyone_has_a_turn(self):
        """Two messages whose windows follow each other: neither waits until the other is through."""
        clock, order = Time(), []
        cell = {"messages": [{"frames": 32, "sibs": [5]}, {"frames": 32, "sibs": [4]}], "window_ms": 10, "uplink": -1}
        m = [neighbours.Message(cell, i, neighbours.Clock([(5.0, 0, 0)] * 2)) for i in range(2)]
        for i in range(2):
            m[i].took = lambda k, *_, i=i: (order.append(i), m[i].left.remove(k), m[i].snapshots.append(b""))

        def snapshot():
            clock.now += 0.03
        with mock.patch.object(neighbours, "time", clock):
            neighbours.record(snapshot, lambda: None, m, lambda _: {"control": [], "whole": [], "late_ms": [], "sibs": []}, clock.now + 60)
        self.assertEqual((order.count(0), order.count(1)), (9, 10))
        self.assertLess(max(abs(order[:n].count(0) - order[:n].count(1)) for n in range(len(order))), 3)

    def test_places(self):
        self.assertEqual(neighbours.places(0, 10, -1), [0, 1, 2, 3, 4, 6, 7, 8, 9])         # 5 is SIB1's
        self.assertEqual(neighbours.places(10, 10, -1), list(range(10)))                    # but not in odd frames
        self.assertEqual(neighbours.places(20, 5, 1), [0, 4])                               # TDD: D S U U D
        self.assertEqual(neighbours.places(30, 20, 2), [0, 3, 4, 5, 8, 9, 10, 13, 14, 18, 19])

    def test_table_of_bands(self):
        numbers = [(first, first + round((high - low) * 10)) for _, low, high, first in bands.DOWNLINK]
        self.assertTrue(all(a[1] <= b[0] for a, b in zip(numbers, numbers[1:])))            # no number twice
        for b in bands.BANDS.values():
            self.assertIn((b.number, b.low, b.high, b.earfcn), bands.DOWNLINK)
        self.assertEqual([bands.carrier(n) for n in (1300, 3050, 6300, 39650, 66986, 68600)],
                         [(3, 1815000), (7, 2650000), (20, 806000), (41, 2496000), (66, 2165000), (71, 618400)])
        self.assertEqual([bands.carrier(n) for n in (5400, 65535, 200000)], [None] * 3)


if __name__ == "__main__":
    unittest.main()
