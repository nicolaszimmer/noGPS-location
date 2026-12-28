# SPDX-License-Identifier: AGPL-3.0-or-later
"""The scan that runs on the Pico W itself (pico/scan.c, radio.c, sync.c), compiled for this computer, with a pretended Wi-Fi chip that hears
a pretended cell: from switching the chip on to the cells' numbers."""

import argparse
import contextlib
import ctypes
import io
import json
import lzma
import os
import pty
import random
import shutil
import struct
import tempfile
import threading
import tty
import unittest
from pathlib import Path
from unittest import mock

from pi5scan import __main__ as cli
from pi5scan import bcm43430, cyw43439, driver, logbook, pico, picoscan, probe

U32, INT, PTR = ctypes.c_uint32, ctypes.c_int, ctypes.c_void_p
KINDS = {"power": (INT, INT), "get": (U32, U32, U32, U32), "put": (None, U32, U32, U32, U32), "read": (None, U32, U32, PTR), "write": (None, U32, U32, PTR),
         "send": (INT, U32, PTR), "receive": (INT, U32, PTR), "clock": (U32,), "rest": (None, U32), "tell": (None, ctypes.c_char_p)}
TYPES = {name: ctypes.CFUNCTYPE(*kinds) for name, kinds in KINDS.items()}
LO = {7: 2628, 8: 2641, 9: 2655, 10: 2669, 11: 2682}
BUS, INSIDE = 0, 1
ARM, RAM = 0x18103000, 0x18104000


# Cells with a SIB1, by their numbers: resource blocks, antennas, message. 397 is of the network 999-01, 88 of 990-030.
SPEAK = {397: (50, 2, "sib1-10MHz-2ports.xz"), 88: (100, 4, "sib1-20MHz-4ports.xz")}
BUSY = {88: "sib1-20MHz-4ports-busy.xz"}        # the same message as the cell sends it in half of the 80 ms: on other resource blocks


class Host(ctypes.Structure):
    _fields_ = list(TYPES.items())


def library(name):
    """A copy of its own: these keep their state in global variables"""
    cli.build(name)
    with tempfile.TemporaryDirectory() as tmp:
        return ctypes.CDLL(shutil.copy(cli.BUILD / name, tmp))


class PretendChip:
    """The bus as the chip shows it, its firmware's commands, and what it hears"""

    def __init__(self, cells, fast=-2.2e-6, noise=60.0, seed=1, switches=False, speaks=()):
        self.scan, self.air = library("pico_scan.so"), []
        for khz, pci, level, *own in cells or [(2650000, 0, 0.0)]:        # own: us later than the others; Hz that its station's carrier is off theirs
            air = library("lte_air.so")
            air.air_record.argtypes = [ctypes.c_double] * 4 + [ctypes.c_float] * 2 + [INT, PTR]
            if pci in speaks:
                prb, ports, message = SPEAK[pci]
                air.sib1 = lzma.decompress((Path(__file__).parent / "data" / message).read_bytes())        # it stays there
                air.air_open(khz, pci, prb, ports, 700, air.sib1, pci + 7)
                if pci in BUSY:
                    air.busy = lzma.decompress((Path(__file__).parent / "data" / BUSY[pci]).read_bytes())
                    air.air_busy(air.busy)
            else:
                air.air_open(khz, pci, 6, 2, 700, None, pci + 7)
            if switches:
                air.air_switches()
            if own[1:]:
                air.air_drifts(ctypes.c_double(own[1]))
            self.air.append((air, khz, level, *own))
        self.scan.scan_start.restype = self.scan.scan_carrier.restype = self.scan.scan_rates.restype = self.scan.round_go.restype = ctypes.c_char_p
        self.scan.host_narrow.argtypes = [PTR, INT, U32, INT, PTR]
        self.scan.host_tone.argtypes = [PTR, INT, ctypes.c_double, ctypes.c_double, ctypes.c_double]
        self.stuck, self.stuck_after = False, []        # after which changes of channel
        self.rates = {}                 # channel: MS/s, where it is not 20.4
        self.tones = []                 # (Hz from the oscillator, strength): the chip's own
        self.fast, self.noise, self.random = fast, noise, random.Random(seed)
        self.us, self.ram, self.regs, self.packets, self.said = 5e6, bytearray(512 * 1024), {ARM + 0x800: 1, RAM + 0x800: 1}, [], []
        self.on, self.running, self.settings, self.channel, self.deaf, self.table, self.up, self.records = False, False, {}, 0, False, b"", False, 0
        self.starts, self.table_at, self.clock_stops = 0, 0x65A88, "lent"
        self.thinks = 0                 # us that the Pico computes after each record for a message
        self.slips, self.asked = 0, 0   # us: by how much its clock is off after each change of channel, and after a pause of a second. On a real chip it was 5 to 30
        self.seen, self.refuse, self.slow_way, self.busy = [], None, 0, []
        self.host = Host(**{name: kind(getattr(self, name)) for name, kind in TYPES.items()})
        self.scan.host_is(ctypes.byref(self.host))
        self.firmware, self.board, self.clm = random.Random(2).randbytes(9000), b"boardrev=1\0\0", bytes(range(256)) * 10
        lo = [LO.get(c, 0) for c in range(12)]
        self.data = struct.pack("<8s3I12H", b"P5PICO1", len(self.firmware), len(self.board), len(self.clm), *lo) + self.firmware + self.board + self.clm

    # the bus
    def power(self, on):
        self.on, self.running, self.us = bool(on), False, self.us + 270e3
        self.since = self.us            # its clock begins at zero
        self.regs, self.table, self.up, self.stuck = {ARM + 0x800: 1, RAM + 0x800: 1}, b"", False, False
        self.starts += on
        return 0

    def get(self, function, address, size):
        self.us += 3
        assert self.on
        return {(INSIDE, 0x1000E): 0x40 | (0x80 if self.running else 0), (BUS, 8): 0x20 if self.running else 0}.get((function, address), 0)

    def put(self, function, address, size, value):
        self.us += 3
        assert self.on and value < 1 << 8 * size

    def read(self, address, size, to):
        self.us += 20
        assert size <= 64 and address // 64 == (address + size - 1) // 64
        ctypes.memmove(to, bytes(self.ram[address:address + size]) if address < len(self.ram) else struct.pack("<I", self.regs.get(address, 0)), size)

    def write(self, address, size, data):
        self.us += 20
        data = ctypes.string_at(data, size)
        assert size <= 64 and address // 64 == (address + size - 1) // 64
        if address < len(self.ram):
            self.ram[address:address + size] = data
        else:
            self.regs[address] = struct.unpack("<I", data)[0]
            if (address, self.regs[address]) == (ARM + 0x800, 0):
                self.boot()

    def boot(self):
        """The firmware runs if all is in its place"""
        end = struct.unpack_from("<I", self.ram, len(self.ram) - 4)[0]
        words = end & 0xFFFF
        self.running = (self.ram[:len(self.firmware)] == self.firmware and end >> 16 == ~words & 0xFFFF and self.regs[RAM + 0x800] == 0
                        and self.ram[-4 - 4 * words:-4] == self.board and self.regs[0x18004010] == 3)
        # The firmware moves its table of channels to somewhere else, as the real one does
        now, size = cyw43439.TABLE, 14 * bcm43430.ROW.size
        if len(self.firmware) < now:
            for channel in range(1, 15):
                mhz = LO.get(channel) or 2407 + 5 * channel
                row = [0] * 33
                row[0], row[1], row[bcm43430.MHZ], row[bcm43430.PLL:bcm43430.PLL + 2] = channel, mhz, mhz, bcm43430.pll(mhz)
                bcm43430.ROW.pack_into(self.ram, now + (channel - 1) * bcm43430.ROW.size, *row)
        self.ram[self.table_at:self.table_at + size] = self.ram[now:now + size]
        self.ram[now:now + size] = bytes(size)
        struct.pack_into("<2H", self.ram, 0x50002, 11, LO[11])      # by chance the same two numbers

    def clock(self):
        self.us += 1
        return int(self.us) & 0xFFFFFFFF

    def rest(self, ms):
        self.us += 1000 * ms

    def tell(self, line):
        self.said.append(json.loads(line))

    # the firmware
    def slip(self):
        self.since += self.random.uniform(-self.slips, self.slips) if self.slips else 0

    def send(self, size, data):
        if self.us - self.asked > 1e6:
            self.slip()
        self.us += 200
        self.asked = self.us
        data = ctypes.string_at(data, size)
        length, check, _, channel, _, begin = struct.unpack_from("<HHBBBB", data)
        cmd, given, flags, _ = struct.unpack_from("<IIII", data, 12)
        assert self.running and (length, check, channel, begin, given) == (size, size ^ 0xFFFF, 0, 12, size - 28)
        status, reply = self.command(cmd, data[28:]) if not (self.refuse and self.refuse in data) else (-14, b"")
        reply = reply.ljust(given, b"\0")[:given]
        self.packets += [struct.pack("<HHBBBBHH", 20, 20 ^ 0xFFFF, 0, 1, 0, 12, 0, 0) + b"event  !",
                         struct.pack("<HHBBBBIHIIIi", 30 + len(reply), 30 + len(reply) ^ 0xFFFF, 0, 0, 0, 14, 0, 0, cmd, len(reply), flags, status) + reply]
        return 0

    def receive(self, us, to):
        if not self.packets:
            self.us += us
            return 0
        self.us += 150
        packet = self.packets.pop(0)
        ctypes.memmove(to, packet, len(packet))
        return len(packet)

    def command(self, cmd, data):
        if cmd not in (driver.WLC_GET_VAR, driver.WLC_SET_VAR):
            self.seen.append(cmd)
            self.up |= cmd == driver.WLC_UP
            return 0, b""
        name, value = data.split(b"\0", 1)
        if cmd == driver.WLC_GET_VAR:
            if name == b"ver":
                return 0, b"wl0: version 7.95.88 (WLTEST)\0"
            if name == b"chanspec":
                return 0, struct.pack("<I", 0x1000 | self.channel)
            return (0, self.record(driver.COLLECT.unpack_from(value))) if name == b"sample_collect" else (0, bytes(4))
        if name == b"clmload":
            flags, kind, size, _ = struct.unpack_from("<HHII", value)
            assert (kind, bool(flags & 2)) == (2, not self.table)
            self.table += value[12:12 + size]
        elif name == b"chanspec":
            wanted = struct.unpack_from("<I", value)[0]
            if not self.up or self.table != self.clm or wanted >> 8 != 0x10:
                return -20, b""
            self.channel, self.deaf = wanted & 0xFF, False
            row = bcm43430.ROW.unpack_from(self.ram, self.table_at + (self.channel - 1) * bcm43430.ROW.size)
            if row[0] or not getattr(self, "blank", False):
                self.lo = (row[bcm43430.PLL] + row[bcm43430.PLL + 1] / 65536) * 37.4 / 12
                assert abs(self.lo - row[bcm43430.MHZ]) < 1e-4 and row[:2] == (self.channel, row[bcm43430.MHZ])
            else:
                self.lo = LO.get(self.channel, 2407 + 5 * self.channel)
            if self.clock_stops == "always" or (self.clock_stops == "lent" and round(self.lo) != LO.get(self.channel, round(self.lo))):
                self.since = self.us        # as on the real chip
            self.slip()
            self.stuck = self.stuck_after.pop(0) if self.stuck_after and self.channel != 1 else False
        elif name == b"phy_deaf":
            self.deaf = True
        self.seen.append(name.decode())
        return 0, b""

    def record(self, asked):
        """As firmware-src/bcm43430.c does it"""
        begin, what, patience, words, turn, less, select, count = asked[1], asked[4], asked[5], asked[7], asked[8], asked[12], asked[15:17], asked[17]
        assert what in (0, 1, 4) and (select, patience) == ((2, 3), 5000) and self.deaf and count * 4 <= 1360 and words <= 8192
        if not words:                       # once more from the last recording
            self.us += 1500
            assert what < 4 and (what == 0 or turn == cyw43439.TIMES)
            return self.raw[4 * turn:4 * (turn + count)] if what == 0 else struct.pack("<2I", *self.span)
        rate = self.rates.get(self.channel, 20.4)
        now = (self.us - self.since) * (1 + self.fast) + 777e3      # the chip's own clock
        self.us += self.slow_way + (self.busy.pop(0) if self.busy else 0) + (84000 if self.stuck else 0)
        late = (begin - now) % 2**32 > 100000
        at = now if late or not begin else now + (begin - now) % 2**32
        began = int(at + 0.5 + self.random.random())
        if what == 1:
            assert turn == cyw43439.TIMES
            self.us += (at - now) + words / rate + 300
            return struct.pack("<2I", began, int(at + 3 + self.random.random() + words / rate))
        raw, more = ctypes.create_string_buffer(4 * words), ctypes.create_string_buffer(4 * words)
        lo = round(self.lo)
        near = [(air, level, *own) for air, khz, level, *own in self.air if abs(khz / 1000 - lo) < 10]      # the receiver's filter
        at_random = at + self.random.random()
        for n, (air, level, *own) in enumerate(near or [(self.air[0][0], 0.0)]):
            air.air_record((at_random - 777e3) / (1 + self.fast) + self.since - sum(own[:1]), lo * 1e6 + 1500, rate * 1e6, -self.fast * 1e9, level,
                           self.noise if not n else 0, words, more if n else raw)
            if n:
                self.scan.host_add(raw, more, words)
        for hz, size in self.tones:
            self.scan.host_tone(raw, words, hz, at, size)
        self.span = began, int(at + 3 + words / rate)
        if what == 0:
            self.raw = raw.raw
            self.us += (at - now) + words / 20.4 + 1500 + self.thinks
            return self.raw[4 * turn:4 * (turn + count)]
        values = min(count * 2 - 2, words // 20)
        out = ctypes.create_string_buffer(2 * values)
        self.scan.host_narrow(raw, values, turn & 0xFFFFFFFF, less, out)
        self.us += (at - now) + words / 20.4 + 6000 * words / 8192
        self.records += 1
        return struct.pack("<I", began) + out.raw

    def start(self):
        return self.scan.scan_start(self.data)


class Scan(unittest.TestCase):
    def test_start(self):
        chip = PretendChip([])
        self.assertIsNone(chip.start())
        self.assertEqual(chip.seen, [*["clmload"] * 3, driver.WLC_SET_PASSIVE_SCAN, "mpc", "country", driver.WLC_UP, "chanspec", "phy_watchdog"])
        self.assertEqual((chip.table, chip.channel), (chip.clm, 1))
        self.assertEqual(chip.scan.scan_carrier(2400000, 160), b"out of reach")
        chip.scan.scan_stop()
        self.assertFalse(chip.on)

    @unittest.skipUnless(all(p.exists() for p in (probe.PICO.firmware, pico.SETTINGS[0], pico.CHANNELS[0])), "needs the chip's firmware")
    def test_start_with_the_real_files(self):
        chip = PretendChip([])
        chip.data = picoscan.data(self.fail)
        chip.firmware = cyw43439.patch(probe.PICO.firmware.read_bytes(), {c: mhz for c, mhz in LO.items()})
        chip.board, chip.clm = pico.SETTINGS[0].read_bytes(), pico.CHANNELS[0].read_bytes()
        self.assertIsNone(chip.start())
        self.assertEqual(chip.table[:len(chip.clm)], chip.clm)
        # Another frequency for a channel, in the real table: only what cyw43439.patch would change, too; and all of it back again
        chip.scan.radio_lend.restype = ctypes.c_char_p
        whole = chip.table_at, chip.table_at + 14 * bcm43430.ROW.size
        before = bytes(chip.ram[slice(*whole)])
        self.assertIsNone(chip.scan.radio_lend(11, 2682, 2651))
        rows = [list(bcm43430.ROW.unpack_from(before, k * bcm43430.ROW.size)) for k in range(14)]
        rows[10][1] = rows[10][bcm43430.MHZ] = 2651
        rows[10][bcm43430.PLL:bcm43430.PLL + 2] = bcm43430.pll(2651)
        self.assertEqual(bytes(chip.ram[slice(*whole)]), b"".join(bcm43430.ROW.pack(*r) for r in rows))
        self.assertIsNone(chip.scan.radio_lend(11, 2682, 0))
        self.assertEqual(bytes(chip.ram[slice(*whole)]), before)

    def test_troubles(self):
        chip = PretendChip([])
        chip.refuse = b"mpc"
        self.assertEqual(chip.start(), b"the firmware refuses: error -14")
        chip.data = b"P5PICO2\0" + chip.data[8:]
        self.assertEqual(chip.start(), b"the data are missing")
        chip = PretendChip([])
        chip.boot = lambda: None
        self.assertEqual(chip.start(), b"the chip's fast clock does not start")

    def test_finds_a_cell(self):
        """Far below the noise, with a crystal that nobody knows, on a frequency that needs another channel than the last one"""
        chip = PretendChip([(2650000, 397, 12.0)])
        self.assertIsNone(chip.start())
        self.assertIsNone(chip.scan.scan_carrier(2650000, 320))
        cell, summary = chip.said
        self.assertEqual((cell["khz"], cell["pci"], summary["cells"]), (2650000, 397, 1))
        self.assertAlmostEqual(summary["crystal_ppm"], -2.2, delta=0.8)      # a microsecond in the 2.5 s that it took
        self.assertLess(summary["late"], 10)
        self.assertAlmostEqual(cell["snr_db"], -2.5, delta=5)
        self.assertEqual(chip.channel, 9)

    def test_weak_cell(self):
        """10 dB below everything else in its middle 1 MHz. A stronger one on another carrier has told the crystal before. Found in 9 of 10 noises, so in most of these."""
        found = []
        for seed in range(1, 6):
            chip = PretendChip([(2630000, 25, 30.0)], seed=seed)
            self.assertIsNone(chip.start())
            self.assertIsNone(chip.scan.scan_carrier(2630000, 160))
            chip.said.clear()
            chip.air = PretendChip([(2650000, 397, 4.4)], seed=seed).air
            self.assertIsNone(chip.scan.scan_carrier(2650000, 640))
            self.assertIn(chip.said[0].get("pci"), (397, None))        # never another one
            found.append(chip.said[0].get("sss", 0) > 5)
        self.assertGreaterEqual(sum(found), 3)

    def test_two_cells_with_the_same_pss(self):
        """The same remainder by 3, in step, and a third one. Each with its own strength, though the two may weaken each other's PSS."""
        def strengths(*cells):
            chip = PretendChip([(2650000, pci, level) for pci, level in cells])
            self.assertIsNone(chip.start())
            self.assertIsNone(chip.scan.scan_carrier(2650000, 320))
            return {c["pci"]: c["level_db"] for c in chip.said[:-1]}
        cells = ((397, 24.0), (100, 20.0), (251, 16.0))
        together = strengths(*cells)
        self.assertEqual(set(together), {397, 100, 251})
        for cell in cells:
            self.assertAlmostEqual(together[cell[0]], strengths(cell)[cell[0]], delta=5)

    def test_cells_of_different_stations(self):
        """They come nearly at the same moment, but their phases wander against each other: 20 Hz are 8 billionths of the carrier"""
        def strengths(*cells):
            chip = PretendChip([(2650000, *cell) for cell in cells])
            self.assertIsNone(chip.start())
            self.assertIsNone(chip.scan.scan_carrier(2650000, 320))
            said = {}
            for c in chip.said[:-1]:
                said.setdefault(c["pci"], c["level_db"])
            return said
        cells = ((397, 26.0, 0.0, 0.0), (120, 18.0, 2.5, 20.0), (251, 14.0, 1.0, -13.0))
        together = strengths(*cells)
        self.assertEqual(set(together), {397, 120, 251})
        for cell in cells:
            self.assertAlmostEqual(together[cell[0]], strengths(cell)[cell[0]], delta=2.5)

    def test_three_cells_in_step(self):
        """Their sync signals come at the same moment on the same tones, and one PSS each"""
        for seed, cells in enumerate(([(397, 20.0), (120, 16.0), (251, 12.0)], [(30, 26.0), (161, 25.0), (478, 24.0)])):
            chip = PretendChip([(2650000, pci, level) for pci, level in cells], seed=seed + 1)
            self.assertIsNone(chip.start())
            self.assertIsNone(chip.scan.scan_carrier(2650000, 320))
            self.assertEqual({c["pci"] for c in chip.said[:-1]}, {pci for pci, _ in cells})

    def test_two_cells_on_one_carrier(self):
        """And one that is not there, beside them"""
        chip = PretendChip([(2650000, 397, 25.0), (2650000, 120, 18.0)])
        self.assertIsNone(chip.start())
        self.assertIsNone(chip.scan.scan_carrier(2650000, 320))
        self.assertEqual({c["pci"] for c in chip.said[:-1]}, {397, 120})
        chip.said.clear()
        self.assertIsNone(chip.scan.scan_carrier(2680000, 160))
        self.assertEqual(([c["cells"] for c in chip.said], chip.channel), ([0], 11))

    def test_crystal_guessed_wrongly(self):
        """A strong cell shows with a guess that is 8 ppm off, but then the crystal's measured value may be anything: with this one it was 11.8 ppm, and nothing was found with that"""
        chip = PretendChip([(2630000, 397, 70.0)], fast=6.4e-6, seed=1)
        self.assertIsNone(chip.start())
        chip.said.clear()
        self.assertIsNone(chip.scan.scan_carrier(2630000, 640))
        self.assertEqual([s["pci"] for s in chip.said if "pci" in s], [397])
        self.assertAlmostEqual(chip.said[-1]["crystal_ppm"], 6.4, delta=0.5)

    def test_own_tones(self):
        """Some of the chip's own tones beside the cell, stronger than it: they spoil what tells its number"""
        chip = PretendChip([(2680000, 85, 20.0)], fast=-1e-6)
        chip.tones = [(-1.8e6, 80), (-2.23e6, 30)]
        self.assertIsNone(chip.start())
        self.assertIsNone(chip.scan.scan_carrier(2680000, 160))
        self.assertEqual([c.get("pci") for c in chip.said], [85, None])
        self.assertGreaterEqual(chip.said[-1]["tones"], 2)

    def test_chip_gets_warm(self):
        """Its crystal moves by some millionths within a minute or two"""
        chip = PretendChip([(2650000, 397, 20.0)], fast=0.3e-6)
        self.assertIsNone(chip.start())
        for fast in (0.3e-6, -1e-6, -4e-6):
            chip.fast = fast
            chip.us += 15e6
            chip.said.clear()
            self.assertIsNone(chip.scan.scan_carrier(2650000, 640))
            self.assertEqual(chip.said[0].get("pci"), 397)
            self.assertAlmostEqual(chip.said[-1]["crystal_ppm"], fast * 1e6, delta=0.6)

    def test_chip_busy_when_the_clocks_are_compared(self):
        """One late answer must not make it wait for every record after that"""
        chip = PretendChip([(2650000, 397, 25.0)], fast=0)
        self.assertIsNone(chip.start())
        chip.busy = [90000, 0, 0, 0, 0] * 40
        self.assertIsNone(chip.scan.scan_carrier(2650000, 160))
        self.assertEqual(chip.said[0].get("pci"), 397)
        self.assertLess(chip.said[-1]["search_ms"], 8000)

    def test_chip_gets_stuck(self):
        """Seen on a real one: after some changes of channel it needs 0.1 s for each request. A new start of the chip is the last resort."""
        for bad, starts in ((1, 1), (4, 2)):
            chip = PretendChip([(2650000, 397, 25.0)], fast=0)
            self.assertIsNone(chip.start())
            chip.stuck_after = [True] * bad
            self.assertIsNone(chip.scan.scan_carrier(2650000, 160))
            self.assertEqual((chip.said[0].get("pci"), chip.said[-1]["again"], chip.starts), (397, bad, starts))
            self.assertLess(chip.said[-1]["search_ms"], 4000)

    def test_rates(self):
        chip = PretendChip([])
        chip.rates = {11: 20.0}
        self.assertIsNone(chip.start())
        self.assertIsNone(chip.scan.scan_rates())
        self.assertEqual([c["channel"] for c in chip.said], [*range(2, 12)])
        for c in chip.said:
            self.assertAlmostEqual(c["rate"], 20.0 if c["channel"] == 11 else 20.4, delta=0.12)

    def test_slow_way_to_the_chip(self):
        chip = PretendChip([(2630000, 25, 25.0)], fast=0)
        self.assertIsNone(chip.start())
        chip.slow_way = 1500            # what takes longer all of a sudden
        self.assertIsNone(chip.scan.scan_carrier(2630000, 160))
        self.assertEqual([c["pci"] for c in chip.said[:-1]], [25])


class Identity(unittest.TestCase):
    """The Pico reads a cell's own message (pico/ident.c)"""

    def who(self, chip, khz, pci=-1):
        chip.scan.scan_who.restype = ctypes.c_char_p
        self.assertIsNone(chip.start())
        self.assertIsNone(chip.scan.scan_who(khz, pci))
        return [s for s in chip.said if "message" in s]

    def test_operator_and_identity(self):
        chip = PretendChip([(2650000, 397, 70.0)], speaks={397})
        cell, = self.who(chip, 2650000)
        self.assertEqual((cell["message"], cell["plmn"], cell["tac"], cell["cell_id"]), ("read", "999-01", 1234, 56789 * 256 + 12))
        self.assertEqual((cell["band"], cell["prb"], cell["ports"], cell["late"]), (7, 50, 2, 0))
        self.assertLess(sum(cell["records"]), 12)
        # The table of channels is as it was, and the search still finds the cell
        for channel, mhz in LO.items():
            row = bcm43430.ROW.unpack_from(chip.ram, chip.table_at + (channel - 1) * bcm43430.ROW.size)
            self.assertEqual((row[0], row[1], row[bcm43430.MHZ], row[bcm43430.PLL:bcm43430.PLL + 2]), (channel, mhz, mhz, bcm43430.pll(mhz)))
        chip.said.clear()
        self.assertIsNone(chip.scan.scan_carrier(2650000, 320))
        self.assertEqual([s["pci"] for s in chip.said if "pci" in s], [397])

    def test_clock_begins_anew(self):
        """The real chip's clock does when a channel has been lent another frequency. Here with each change of channel, and with none."""
        for clock in ("always", "never"):
            with self.subTest(clock):
                chip = PretendChip([(2630000, 88, 70.0), (2650000, 397, 70.0)], speaks={88, 397})
                chip.clock_stops = clock
                self.who(chip, 2630000)
                self.assertIsNone(chip.scan.scan_who(2650000, -1))         # after the clock has already begun anew
                cells = [s for s in chip.said if "message" in s]
                self.assertEqual([(c["pci"], c["message"]) for c in cells], [(88, "read"), (397, "read")])
                self.assertEqual(cells[-1]["jumps"] > 0, clock == "always")

    def test_clock_slips(self):
        """The real chip's clock is off by some microseconds after each change of channel and each pause, so nothing may be measured across one"""
        chip = PretendChip([(2630000, 397, 70.0)], fast=6.4e-6, speaks={397}, seed=1)
        chip.slips = 15
        for again in range(2):
            cell, = self.who(chip, 2630000) if not again else [s for s in (chip.said.clear(), chip.scan.scan_who(2630000, -1), chip.said)[2] if "message" in s]
            self.assertEqual(cell["message"], "read")

    def test_gives_up_in_time(self):
        """A real Pico once computed for two minutes on each cell that it could not read. So there is a limit"""
        chip = PretendChip([(2650000, 101, 70.0)])
        chip.thinks = 5e6
        cell, = self.who(chip, 2650000)
        self.assertEqual(cell["message"], "took too long")
        self.assertLess(chip.us, 90e6)
        chip.thinks = 0
        chip.said.clear()
        self.assertIsNone(chip.scan.scan_who(2650000, -1))          # and it goes on as usual
        self.assertEqual([s["message"] for s in chip.said if "message" in s], ["no SIB1"])

    def test_whole_width_and_four_antennas(self):
        """And the cell sends its message now on five, now on six resource blocks, as real ones do"""
        chip = PretendChip([(2630000, 88, 80.0)], speaks={88}, seed=3)
        cell, = self.who(chip, 2630000, 88)
        self.assertEqual((cell["message"], cell.get("plmn"), cell.get("tac"), cell.get("cell_id"), cell.get("prb"), cell.get("ports")), ("read", "990-030", 42503, 71528959, 100, 4))

    def test_weak_and_beside_another(self):
        """8 dB below the noise, on a carrier between two whole MHz, with a crystal that is far off; and the stronger cell there says nothing"""
        chip = PretendChip([(2650300, 397, 24.0), (2650300, 101, 24.0, 1700)], fast=7e-6, speaks={397})
        cells = {c["pci"]: c for c in self.who(chip, 2650300)}
        self.assertEqual((cells[397]["message"], cells[397].get("cell_id")), ("read", 56789 * 256 + 12))
        self.assertEqual(cells[101]["message"], "no SIB1")

    def test_learns_from_strong_cells(self):
        """What a strong cell's MIB says, and the oscillator's error, make weak cells readable: 12.5 dB below the noise, most of them. Straight at the reader, without a chip."""
        scan, air, rng = library("pico_scan.so"), library("lte_air.so"), random.Random(4)
        f, d = ctypes.c_float, ctypes.c_double
        air.air_record.argtypes = [d, d, d, d, f, f, INT, PTR]
        scan.ident_begin.argtypes, scan.ident_next.argtypes, scan.ident_add.argtypes = [PTR, INT, U32, d, d], [U32], [U32]
        scan.ident_next.restype, scan.ident_record.restype = U32, PTR
        prb, ports, message = SPEAK[397]
        sib1, room = lzma.decompress((Path(__file__).parent / "data" / message).read_bytes()), ctypes.create_string_buffer(scan.ident_room())

        def read(level, seed):
            air.air_open(2650000, 397, prb, ports, rng.randrange(1024), sib1, seed)
            crystal, error = rng.uniform(-1e-5, 1e-5), rng.uniform(-1e-7, 1e-7)         # and by how much it is known wrongly
            off = 1000 + rng.uniform(-200, 200)                                         # Hz: the oscillator's own
            scan.ident_begin(room, 397, 30000, crystal + error, -1e6 - 2650e6 * (crystal + error))
            now, state = 40000, 0
            while not state:
                at = scan.ident_next(now + 1000)
                air.air_record((at + rng.random()) / (1 + crystal), 2651e6 + off, 20.4e6, -crystal * 1e9, 60 * 10 ** (level / 20), 60, 8192, scan.ident_record())
                state, now = scan.ident_add(at), at + 350000
            return state == 1
        self.assertTrue(read(5, 1))
        self.assertGreaterEqual(sum(read(-12.5, seed) for seed in range(2, 32)), 24)

    def test_troubles(self):
        chip = PretendChip([(2650000, 397, 70.0)], speaks={397})
        self.assertIsNone(chip.start())
        self.assertIsNone(chip.scan.scan_carrier(2650000, 320))
        chip.ram[chip.table_at:chip.table_at + 924] = bytes(924)
        chip.scan.scan_who.restype = ctypes.c_char_p
        self.assertEqual(chip.scan.scan_who(2650000, 397), b"the firmware's table of channels is nowhere")


class Rounds(unittest.TestCase):
    """Scans that remember (pico/round.c). The chip is switched off for a minute between them."""

    def round(self, chip, discover_ms=0, wanted=()):
        chip.said.clear()
        begun = chip.us
        self.assertIsNone(chip.start())
        self.assertIsNone(chip.scan.round_go(discover_ms, (INT * 16)(*wanted), len(wanted), None))
        took = (chip.us - begun) / 1e6
        chip.scan.scan_stop()
        chip.us += 60e6
        self.unconfirmed = {s["pci"] for s in chip.said if "unconfirmed" in s}
        lines = [s for s in chip.said if "pci" in s and "unconfirmed" not in s]
        return {s["pci"] for s in lines if "missing" not in s}, {s["pci"]: s["missing"] for s in lines if "missing" in s}, chip.said[-1], took

    def test_tells_how_much_later(self):
        """Two cells of one carrier: the difference of their times says how much farther one station is, 300 m for 1 us. Once whole us were all that was left of it."""
        class Cell(ctypes.Structure):       # struct round_cell
            _fields_ = [("khz", INT), ("pci", INT), *((name, ctypes.c_float) for name in ("snr", "level", "after")), *((name, ctypes.c_bool) for name in ("missing", "unconfirmed", "clear"))]
        for later in (2.4, 5.5):
            chip, cells = PretendChip([(2650000, 271, 40.0), (2650000, 348, 40.0, later)], fast=6e-6, seed=int(10 * later)), ctypes.POINTER(Cell)()
            self.round(chip, 0, (2650000,))
            after = {cells[k].pci: cells[k].after for k in range(chip.scan.round_result(ctypes.byref(cells)))}
            self.assertAlmostEqual((after[348] - after[271] + 2500) % 5000 - 2500, later, delta=0.45)

    def test_remembers(self):
        chip = PretendChip([(2630000, 25, 25.0), (2650000, 397, 24.0), (2650000, 251, 12.0)])
        everything = {25, 397, 251}
        found, missing, summary, first = self.round(chip, wanted=(2630000, 2650000))
        self.assertEqual((found, missing, summary["new"]), (everything, {}, 3))
        found, missing, summary, second = self.round(chip)
        self.assertEqual((found, missing, summary["new"], summary["moved"]), (everything, {}, 0, False))
        self.assertLess(second, 0.7 * first)
        air = chip.air
        chip.air = [a for a in air if a[2] != 24.0]         # one is silent
        self.round(chip)
        found, missing, summary, _ = self.round(chip)
        self.assertEqual((found, missing, summary["moved"]), ({25, 251}, {397: 2}, False))
        chip.air = air
        self.assertEqual(self.round(chip)[:2], (everything, {}))
        chip.scan.round_forget()
        self.assertEqual(self.round(chip)[0], set())

    def test_clock_begins_anew_with_each_channel(self):
        """What is known about a cell on another channel still tells when to listen to it"""
        took = {}
        for clock in ("never", "always"):
            chip = PretendChip([(2630000, 25, 25.0), (2650000, 397, 24.0), (2680000, 251, 20.0)])
            chip.clock_stops = clock
            self.round(chip, wanted=(2630000, 2650000, 2680000))
            for _ in range(2):
                found, missing, summary, took[clock] = self.round(chip)
                self.assertEqual((found, missing, summary["new"], summary["moved"]), ({25, 397, 251}, {}, 0, False))
            self.assertEqual(summary["jumps"] > 0, clock == "always")
        self.assertLess(took["always"], 1.15 * took["never"])

    def test_another_place(self):
        """The same carriers, other cells: a full search at once. And back again."""
        chip = PretendChip([(2630000, 25, 25.0), (2650000, 397, 24.0)])
        for _ in range(3):
            self.round(chip, wanted=(2630000, 2650000))
        home, chip.air = chip.air, PretendChip([(2630000, 301, 20.0), (2650000, 44, 24.0)]).air
        found, missing, summary, _ = self.round(chip)
        self.assertEqual((found, missing, summary["moved"]), ({301, 44}, {25: 1, 397: 1}, True))
        self.assertEqual(self.round(chip)[0], {301, 44})
        chip.air = home
        self.assertEqual(self.round(chip)[0], {25, 397})

    def test_most_are_silent_but_one(self):
        """Cells come and go. While one that is always there is heard, it is still the same place."""
        chip = PretendChip([(2630000, 25, 25.0), (2650000, 397, 24.0), (2650000, 251, 18.0)])
        for _ in range(3):
            self.round(chip, wanted=(2630000, 2650000))
        chip.air = chip.air[:1]
        found, missing, summary, _ = self.round(chip)
        self.assertEqual((found, missing, summary["moved"]), ({25}, {397: 1, 251: 1}, False))

    def test_weak_cell_is_confirmed_by_a_second_round(self):
        for seed in range(1, 21):               # so weak that it is there in a third of the noises
            chip = PretendChip([(2630000, 25, 28.0), (2650000, 397, 3.6)], seed=seed)
            found = self.round(chip, wanted=(2630000, 2650000))[0]
            if self.unconfirmed:
                break
        self.assertEqual((found, self.unconfirmed), ({25, 397}, {397}))
        self.round(chip)
        self.assertEqual(self.unconfirmed, set())

    def test_discovers(self):
        """A carrier nobody has named, with a crystal nobody knows"""
        chip = PretendChip([(2622600, 91, 25.0)], fast=6e-6)
        found, _, summary, _ = self.round(chip, 6000)
        self.assertEqual((found, summary["new"]), ({91}, 1))
        self.assertAlmostEqual(chip.said[0]["khz"], 2622600)
        self.assertEqual(self.round(chip)[0], {91})

    def test_nothing_there(self):
        chip = PretendChip([])
        found, _, summary, _ = self.round(chip, 12000)
        self.assertEqual((found, summary["remembered"]), (set(), 0))
        self.assertGreater(summary["band"], 2)

    def test_chip_starts_anew_meanwhile(self):
        """Then its clock begins at zero, and the known times are of no use until a cell is found again"""
        chip = PretendChip([(2630000, 25, 25.0), (2650000, 397, 24.0)])
        self.round(chip, wanted=(2630000, 2650000))
        starts = chip.starts
        chip.stuck_after = [False, True, True, True]
        found, _, _, _ = self.round(chip)
        self.assertGreater(chip.starts, starts + 1)
        self.assertEqual(found, {25, 397})


class Asking(unittest.TestCase):
    """The computer's side, with a pretended Pico at the other end of the line"""

    def answers(self, *said, ask=lambda: picoscan.scan([2650000, 2630000], 320, False, lambda _: None)):
        ours, theirs = pty.openpty()
        tty.setraw(theirs)
        self.addCleanup(os.close, ours)
        heard = []

        def play():
            for lines in said:
                text = b""
                while not text.endswith(b"\n"):
                    text += os.read(ours, 100)
                heard.append(text.decode().strip())
                os.write(ours, "".join(line + "\r\n" for line in lines).encode())
        thread = threading.Thread(target=play, daemon=True)
        thread.start()
        out = io.StringIO()
        with mock.patch.object(pico, "ports", lambda: [os.ttyname(theirs)]), contextlib.redirect_stdout(out):
            try:
                return ask(), heard, out.getvalue()
            finally:
                os.close(theirs)

    def test_log(self):
        """Every question gets its own answer, also after the settings, which have a name in them as the greeting has"""
        settings = '{"every_s":300,"discover_ms":5000,"name":"bicycle","khz":[2650000],"boot":3,"seconds":70,"used":4096,"room":1040384}'
        args = argparse.Namespace(name=None, start=None, stop=False, now=False, json=True, upload=None, clear=False, port=None, mhz=[], discover=5, wifi=None, wifi_off=False, send=False)
        _, heard, out = self.answers(['{"name":"pi5-lte-scan scan 3"}'], ['{"done":"time","ms":0}'], [settings, '{"done":"status","ms":0}'],
                                     ['{"kind":1,"hex":"0000000003000001"}', '{"kind":4,"hex":"0f000000030068"}', '{"done":"log","ms":0}'],
                                     ['{"battery_mv":3904,"battery_ma":-85.3}', '{"done":"battery","ms":1800}'], ask=lambda: logbook.run(args, lambda _: None))
        self.assertEqual([h.split()[0] for h in heard], ["hello", "time", "status", "log", "battery"])
        said = json.loads(out)
        self.assertEqual((said["device"], said["observations"], said["battery_mv"]), ("bicycle", [], 3904))

    def test_scan(self):
        cell = {"khz": 2650000, "pci": 397, "snr_db": -3.2, "level_db": 140.1, "pss": 9.1, "sss": 7.7}
        cells, heard, out = self.answers(['{"name":"pi5-lte-scan scan 3"}'], ['{"done":"on","ms":900}'],
                                         ["half a li", json.dumps(cell), '{"khz":2650000,"cells":1}', '{"khz":2630000,"cells":0}', '{"done":"scan","ms":9}'],
                                         ['{"done":"off","ms":1}'])
        self.assertEqual((cells, heard), ([cell], ["hello", "on", "scan 320 2650000 2630000", "off"]))
        self.assertIn("2650.0 MHz  PCI 397   -3.2 dB", out)

    def test_adaptive(self):
        cell = {"khz": 2650000, "pci": 397, "snr_db": -3.2, "level_db": 140.1, "pss": 9.1, "sss": 7.7}
        summary = {"round": 4, "found": 1, "new": 0, "missing": 1, "remembered": 2, "moved": False, "known_ms": 9100, "discover_ms": 5000, "band": 12}
        notes = []
        one = (['{"done":"on","ms":900}'], [json.dumps(cell), json.dumps(cell), '{"khz":2650000,"pci":397,"unconfirmed":true}', '{"khz":2630000,"pci":25,"missing":2}', json.dumps(summary), '{"done":"round","ms":9}'],
               ['{"done":"off","ms":1}'])
        cells, heard, out = self.answers(['{"name":"pi5-lte-scan scan 3"}'], ['{"done":"forget","ms":0}'], *one, *one,
                                         ask=lambda: picoscan.adaptive([2650000], 2, 0, 5, True, False, notes.append))
        self.assertEqual((cells, heard), ([{**cell, "unconfirmed": True}], ["hello", "forget", *["on", "round 5000 2650000", "off"] * 2]))
        self.assertEqual(out.count("2650.0 MHz  PCI 397   -3.2 dB"), 2)
        self.assertEqual(out.count("not confirmed yet"), 2)
        self.assertIn("2630.0 MHz  PCI  25  not heard, 2 times in a row", out)
        self.assertRegex(notes[-1], "round 4: 1 cells, 0 of them new, 1 not heard. 9 s for what was known, 5 s for the unknown, 12 %")

    def test_wrong_program_and_trouble(self):
        with self.assertRaisesRegex(pico.PicoError, "another program"):
            self.answers(['{"name":"blink"}'])
        with self.assertRaisesRegex(pico.PicoError, "on: the chip takes no command"):
            self.answers(['{"name":"pi5-lte-scan scan 3"}'], ['{"error":"on: the chip takes no command"}'])


if __name__ == "__main__":
    unittest.main()
