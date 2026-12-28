# SPDX-License-Identifier: AGPL-3.0-or-later
"""The Pico W's chip (CYW43439): the patch, and the patched firmware's own machine code in an ARM emulator. Needs the firmware (see
pi5scan/cyw43439.py) and 'pip install unicorn'. The chip's ROM is not needed: Python plays the few functions of it that matter here."""

import cmath
import ctypes
import math
import random
import struct
import unittest
from pathlib import Path

from pi5scan import __main__ as cli
from pi5scan import cyw43439 as chip
from tests import test_bcm43430 as zero
from tests.test_bcm43430 import IN, OUT, PI, REGS, ROM, SCRATCH, SHARED, SHIM

IMAGE = Path(__file__).resolve().parent.parent / "firmware/43439A0-mfgtest.bin"
HANDLER, CAPTURE_GET, CALIBRATE = 0x11BB0, 0x298, 0x15BEC
SETTINGS = 0x138400
RECEIVER, WITH_TONES = 0x86FDD4, (0x874420, 0x872770, 0x872848, 0x874BB8, 0x870B40, 0x873E18)     # the calibration's parts


class Firmware(zero.Firmware):
    def __init__(self, image: bytes):
        uc = zero.uc
        self.cpu = u = uc.Uc(uc.UC_ARCH_ARM, uc.UC_MODE_THUMB | uc.UC_MODE_MCLASS)
        u.mem_map(0, 0x80000)
        u.mem_write(0, image)
        u.mem_map(0x100000, 0x100000)
        u.mem_map(ROM, 0xA0000)
        u.mem_write(ROM, b"\x70\x47" * 0x50000)
        self.phy, self.radio, self.starts, self.called, self.dc = {}, {}, [], [], 0
        self.us, self.rate = 1000.0, 40
        for at, value in ((PI + 56, SHARED), (PI + 64, SCRATCH), (PI + 68, REGS), (SHARED + 16, SHIM), (PI + 1008, SETTINGS), (SETTINGS, SETTINGS + 16)):
            u.mem_write(at, struct.pack("<I", value))
        u.hook_add(uc.UC_HOOK_CODE, self.on_rom, begin=ROM, end=ROM + 0xA0000)
        u.hook_add(uc.UC_HOOK_CODE, self.on_port, begin=0x15F1E, end=0x15F26)
        u.hook_add(uc.UC_HOOK_MEM_WRITE, self.on_register, begin=REGS, end=REGS + 0xFFF)
        u.hook_add(uc.UC_HOOK_MEM_READ, self.on_clock, begin=REGS + 0x180, end=REGS + 0x183)
        self.fifo = self.recorded = 0

    memory = None

    def sample(self, word):
        return self.memory[word] if self.memory else super().sample(word)

    def on_port(self, _u, address, *_):
        super().on_port(None, {0x15F1E: 0x33F1C, 0x15F24: 0x33F22}.get(address, 0))

    def on_rom(self, _u, address, *_):
        r, value = self.registers(), 0
        if address == 0x86BF38:
            self.phy_write(r[1], self.phy.get(r[1], 0) & ~r[2] | r[3] & r[2])
        elif address == 0x86BF9C:
            self.phy_write(r[1], r[2])
        elif address == 0x86BF78:
            value = self.phy.get(r[1], 0)
        elif address == 0x806FA4:
            self.cpu.mem_write(r[0], bytes(self.cpu.mem_read(r[1], r[2])))
        else:
            self.called.append(address)
            value = {0x86F1F4: SCRATCH, 0x87121C: 40}.get(address, 0)       # memory for the player; the length of its tone
        self.leave(value)


@unittest.skipUnless(IMAGE.exists(), f"no {IMAGE.name} (see URL in pi5scan/cyw43439.py)")
class Patch(unittest.TestCase):
    def setUp(self):
        self.image = IMAGE.read_bytes()

    def test_table(self):
        self.assertEqual([r[1] for r in chip.rows(self.image)], [*range(2412, 2473, 5), 2484])
        rows = chip.rows(chip.patch(self.image, {8: 2650}))
        self.assertEqual((rows[7][0], rows[7][1], rows[7][20:22]), (8, 2650, chip.pll(2650)))

    def test_only_the_known_places_change(self):
        new = chip.patch(self.image, {})
        places = [(a, a + len(b)) for a, _, b in chip.CHANGES] + [(chip.CAPTURE, 0x15534)]
        self.assertEqual([hex(i) for i in range(len(new)) if new[i] != self.image[i] and not any(a <= i < b for a, b in places)], [])
        self.assertLessEqual(chip.CAPTURE + len(chip.CAPTURE_CODE), chip.AUX)
        self.assertLessEqual(chip.AUX + len(chip.AUX_CODE), 0x15534)

    def test_refuses(self):
        for image, tunings in ((self.image[:-1] + b"x", {}), (self.image, {1: 2650})):
            with self.assertRaises(chip.FirmwareError):
                chip.patch(image, tunings)


@unittest.skipUnless(IMAGE.exists() and zero.uc, "needs the firmware and unicorn")
class Machine(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.image = IMAGE.read_bytes()
        cls.patched = chip.patch(cls.image, {8: 2650})

    def test_calibrates_only_the_receiver(self):
        for image, tones in ((self.image, True), (self.patched, False)):
            for what in (0x1F0, 8, 16):         # after a change of channel and by the watchdog, by command, on a short visit
                with self.subTest(patched=not tones, what=what):
                    fw = Firmware(image)
                    fw.call(CALIBRATE, PI, what)
                    self.assertTrue(fw.finished)
                    self.assertIn(RECEIVER, fw.called)
                    self.assertEqual(any(a in WITH_TONES for a in fw.called), tones and what != 16)

    def test_player_starts_nothing(self):
        for image, starts in ((self.image, True), (self.patched, False)):
            fw = Firmware(image)
            fw.call(chip.PLAY, PI, 80, 0xFFFF, 0, stack=(0, 0, 0, 0))
            self.assertTrue(fw.finished)
            self.assertEqual(chip.START_TONE in fw.called, starts)

    def request(self, fw, record, first, words, what=0, begin=0, shift=0):
        """Through the firmware's command handler, with room for one packet"""
        fw.cpu.mem_write(IN, struct.pack("<IIHHbxHHHII8BH", 0, begin, 2, 48, what, 4000, 0, 0, record, first, 0, 0, 0, shift, 0, 0, 2, 3, words)
                         .ljust(48, b"\0"))
        code = fw.call(HANDLER, PI, CAPTURE_GET, 0, IN, stack=(48, OUT, 1400))
        self.assertTrue(fw.finished)
        return code, struct.unpack(f"<{words}I", fw.cpu.mem_read(OUT, 4 * words))

    def test_capture(self):
        fw, data = Firmware(self.patched), ()
        for first in range(0, 8192, 320):
            words = min(320, 8192 - first)
            code, part = self.request(fw, 0 if first else 8192, first, words)
            self.assertEqual(code, 0)
            data += part
        self.assertEqual(data, tuple(i * 2654435761 & 0xFFFFFFFF for i in range(8192)))
        self.assertEqual(fw.phy[0x7D1] & 0x303F, 0x3002)
        self.assertEqual((fw.phy[0x7D0] & 3, fw.phy[0x7D5] & 1, fw.phy[0x7E9], fw.starts), (0, 0, 0, []))

    def test_narrow(self):
        """What the chip makes of a recording for one carrier, against the same in floating point: a carrier with noise, 3 MHz off, among others"""
        cli.build("pico_scan.so")
        noise, off = random.Random(1), -3e6 / 20.4e6
        x = [complex(noise.gauss(0, 60), noise.gauss(0, 60)) + 90 * cmath.exp(2j * math.pi * k * (off + 0.004)) + 300 * cmath.exp(2j * math.pi * k * 0.31)
             for k in range(8192)]
        words = [(round(v.real) & 0x1FFF) << 13 | round(v.imag) & 0x1FFF for v in x]
        fw = Firmware(self.patched)
        fw.memory = words
        self.request(fw, 8192, 0, 1, begin=7000)
        code, answer = self.request(fw, 0, round(off * 2**32) & 0xFFFFFFFF, 205, what=4, shift=16)
        self.assertEqual(code, 0)
        self.assertAlmostEqual(answer[0], 7000, delta=8)
        data = struct.pack("<204I", *answer[1:])
        got = [complex(*struct.unpack_from("<bb", data, 2 * n)) for n in range(1, 408)]
        y = [v * cmath.exp(-2j * math.pi * k * off) for k, v in enumerate(x)]
        want = [sum((20 - abs(d + 0.5) + 0.5) * y[20 * n + 20 + d] for d in range(-20, 20)) * 127 / 2**16 for n in range(407)]
        error = sum(abs(a - b) ** 2 for a, b in zip(got, want)) / sum(abs(b) ** 2 for b in want)
        self.assertLess(error, 0.01)
        host, same = ctypes.CDLL(str(cli.BUILD / "pico_scan.so")), ctypes.create_string_buffer(816)      # what the scan's tests use instead
        host.host_narrow((ctypes.c_uint32 * 8192)(*words), 408, ctypes.c_uint32(round(off * 2**32) & 0xFFFFFFFF), 16, same)
        self.assertEqual(same.raw, data)
        self.assertGreater(max(abs(b) for b in want), 30)

    def test_begins_on_time(self):
        for wanted, begins in ((5000, 5000), (0, 1000), (900, 1000), (2**32 - 5, 1000)):       # later, now, past, past
            fw = Firmware(self.patched)
            self.request(fw, 1000, 0, 1, begin=wanted)
            begin, end = self.request(fw, 0, chip.TIMES, 2, what=1)[1]
            self.assertAlmostEqual(begin, begins, delta=8)
            self.assertAlmostEqual(end - begin, 1000 / fw.rate, delta=3)

    def test_never_more_than_a_packet(self):
        fw = Firmware(self.patched)
        fw.cpu.mem_write(OUT + 1400, b"free")
        fw.cpu.mem_write(IN, struct.pack("<IIHHbxHHHII8BH", 0, 0, 2, 48, 0, 400, 0, 0, 4096, 0, *[0] * 8, 60000).ljust(48, b"\0"))
        self.assertEqual(fw.call(HANDLER, PI, CAPTURE_GET, 0, IN, stack=(48, OUT, 1400)), 0)
        self.assertEqual(bytes(fw.cpu.mem_read(OUT + 1400, 4)), b"free")

    def test_registers_and_memory(self):
        fw = Firmware(self.patched)
        fw.phy[0x440] = 0x201
        self.assertEqual(self.request(fw, 0, 0x440, 1, what=2)[1], (0x201,))
        fw.radio[78] = 0x123
        self.assertEqual(self.request(fw, 0, 78, 1, what=3)[1], (0x123,))
        self.assertEqual(struct.pack("<8I", *self.request(fw, 0, 0x1000, 8, what=1)[1]), self.patched[0x1000:0x1020])


if __name__ == "__main__":
    unittest.main()
