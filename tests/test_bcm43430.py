# SPDX-License-Identifier: AGPL-3.0-or-later
"""The small chip (BCM43430A1): the patch, and the patched firmware's own machine code in an ARM emulator. Needs the firmware
(see pi5scan/bcm43430.py) and 'pip install unicorn'."""

import struct
import unittest
from fractions import Fraction
from pathlib import Path

from pi5scan import bcm43430 as chip

try:
    import unicorn as uc
    from unicorn import arm_const as arm
except ImportError:
    uc = None
IMAGE = Path(__file__).resolve().parent.parent / "firmware/4343WA1-mfgtest.bin"

ROM, PI, PHY, REGS, SHARED, SHIM, OUT, IN, SCRATCH, STACK, END = (
    0x800000, 0x100000, 0x110000, 0x120000, 0x130000, 0x138000, 0x140000, 0x150000, 0x160000, 0x1F0000, 0x1FF000)
CAPTURE_GET, CHANSPEC_SET, HANDLER, TUNE = 0x296, 0x33D4E, 0x283C0, 0x2D7E8


class Firmware:
    """The firmware's RAM with the hardware and the ROM behind it played by Python: PHY and radio registers behind their address
    and data ports, the sample memory, a clock."""

    def __init__(self, image: bytes, channel: int = 1):
        self.cpu = u = uc.Uc(uc.UC_ARCH_ARM, uc.UC_MODE_THUMB | uc.UC_MODE_MCLASS)
        u.mem_map(0, 0x80000)
        u.mem_write(0, image)
        u.mem_map(0x100000, 0x100000)
        u.mem_map(ROM, 0xA0000)
        u.mem_write(ROM, b"\x70\x47" * 0x50000)
        self.phy, self.radio, self.starts, self.unknown, self.dc = {}, {}, [], set(), 0
        self.us = 1000.0        # the microsecond clock
        self.rate = 40
        for at, value in ((PI + 56, SHARED), (PI + 248, PHY), (PI + 252, REGS), (SHARED + 16, SHIM), (PHY + 1572, chip.TABLE)):
            u.mem_write(at, struct.pack("<I", value))
        for at in range(PI + 1700, PI + 1800, 4):       # structures whose use does not matter here
            u.mem_write(at, struct.pack("<I", SCRATCH))
        u.mem_write(PI + 266, struct.pack("<H", 0x1000 | channel))
        u.hook_add(uc.UC_HOOK_CODE, self.on_rom, begin=ROM, end=ROM + 0xA0000)
        u.hook_add(uc.UC_HOOK_CODE, self.on_port, begin=0x33F1C, end=0x33F24)
        u.hook_add(uc.UC_HOOK_CODE, self.on_copy, begin=0x2264, end=0x2265)
        u.hook_add(uc.UC_HOOK_MEM_WRITE, self.on_register, begin=REGS, end=REGS + 0xFFF)
        u.hook_add(uc.UC_HOOK_MEM_READ, self.on_clock, begin=REGS + 0x180, end=REGS + 0x183)
        self.fifo = self.recorded = 0

    def registers(self):
        return [self.cpu.reg_read(r) for r in (arm.UC_ARM_REG_R0, arm.UC_ARM_REG_R1, arm.UC_ARM_REG_R2, arm.UC_ARM_REG_R3)]

    def leave(self, value=0):
        self.cpu.reg_write(arm.UC_ARM_REG_R0, value & 0xFFFFFFFF)
        self.cpu.reg_write(arm.UC_ARM_REG_PC, self.cpu.reg_read(arm.UC_ARM_REG_LR) | 1)

    def u16(self, at):
        return struct.unpack("<H", self.cpu.mem_read(at, 2))[0]

    def on_rom(self, _u, address, *_):
        r = self.registers()
        if address == 0x803B14:
            self.cpu.mem_write(r[0], bytes([r[1] & 255]) * r[2])
        elif address == 0x8081F0:
            self.time(r[0])
        else:
            self.unknown.add(address)
        self.leave()

    def on_copy(self, *_):
        to, source, n, _ = self.registers()
        self.cpu.mem_write(to, bytes(self.cpu.mem_read(source, n)))
        self.leave()

    def on_port(self, _u, address, *_):
        """The sample memory."""
        if address == 0x33F1C:
            self.fifo = self.registers()[1] // 4
            self.leave()
        elif address == 0x33F22:
            self.fifo += 1
            self.leave(self.sample(self.fifo - 1))

    def sample(self, word):
        return word * 2654435761 & 0xFFFFFFFF if word < self.recorded else 0xDEAD0000 | word

    def on_clock(self, *_):
        """Reading the clock takes a while, too."""
        self.time(0.5)
        self.cpu.mem_write(REGS + 0x180, struct.pack("<I", int(self.us)))

    def time(self, us):
        """The collector runs, up to the stop pointer, as soon as 0x7D0 is on: seen on a real chip. 0x7D5 comes last but starts nothing."""
        self.us += us
        if self.phy.get(0x7D0, 0) & 1 and self.u16(REGS + 0x492) & 0x32 == 0x32:
            self.recorded = min(self.recorded + int(self.rate * us), self.u16(REGS + 0x554))
            self.cpu.mem_write(REGS + 0x556, struct.pack("<H", self.recorded))
            self.recorded += self.recorded == self.u16(REGS + 0x554)

    def on_register(self, _u, _access, address, size, value, _data):
        at = address - REGS
        if at in (1020, 1022):
            if at == 1020:
                self.selected = value & 0xFFFF
            if at == 1022 or size == 4:
                self.phy_write(self.selected, value >> 16 & 0xFFFF if size == 4 else value & 0xFFFF)
            self.answer = self.phy.get(self.selected, 0)
            self.cpu.mem_write(REGS + 1022, struct.pack("<H", self.answer))
        elif at in (984, 986):
            if at == 984:
                self.radio_at = value & 0xFFFF
            if at == 986 or size == 4:
                self.radio[self.radio_at] = value >> 16 & 0xFFFF if size == 4 else value & 0xFFFF
            self.cpu.mem_write(REGS + 986, struct.pack("<H", self.radio.get(self.radio_at, 0)))

    def phy_write(self, reg, value):
        self.phy[reg] = value
        self.dc += reg == 0x44A and value & 1       # a round of the receiver's DC calibration
        if reg == 0x63F and value & 1 or reg == 0x453 and value & 0x8000:
            self.starts.append((reg, value, hex(self.cpu.reg_read(arm.UC_ARM_REG_LR))))

    def call(self, address, *args, stack=(), limit=30_000_000):
        u = self.cpu
        for reg, value in zip((arm.UC_ARM_REG_R0, arm.UC_ARM_REG_R1, arm.UC_ARM_REG_R2, arm.UC_ARM_REG_R3), args):
            u.reg_write(reg, value)
        u.mem_write(STACK, struct.pack(f"<{len(stack)}I", *stack))
        u.reg_write(arm.UC_ARM_REG_SP, STACK)
        u.reg_write(arm.UC_ARM_REG_LR, END | 1)
        u.emu_start(address | 1, END, count=limit)
        self.finished = u.reg_read(arm.UC_ARM_REG_PC) == END
        r = u.reg_read(arm.UC_ARM_REG_R0)
        return r - (r >> 31 << 32)


@unittest.skipUnless(IMAGE.exists(), f"no {IMAGE.name} (see URL in pi5scan/bcm43430.py)")
class Patch(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.image = IMAGE.read_bytes()
        cls.patched = chip.patch(cls.image, {7: 2630, 8: 2650, 9: Fraction(26801, 10)})

    def test_table(self):
        self.assertEqual([r[1] for r in chip.rows(self.image)], [*range(2412, 2473, 5), 2484])
        rows = chip.rows(self.patched)
        self.assertEqual([r[1] for r in rows], [2412, 2417, 2422, 2427, 2432, 2437, 2630, 2650, 2680, 2457, 2462, 2467, 2472, 2484])
        self.assertAlmostEqual((rows[8][20] + rows[8][21] / 2**16) * 37.4 / 12, 2680.1, places=4)
        self.assertEqual(rows[7][2:17], chip.rows(self.image)[13][2:17])

    def test_only_the_known_places_change(self):
        new = chip.patch(self.image, {})
        places = [(a, a + 4) for a, *_ in chip.CALLS] + [(chip.POINTER[0], chip.POINTER[0] + 4), (chip.CAPTURE, 0x330E6), (chip.AUX, 0x284F6)]
        places += [(a, a + 2) for a, *_ in chip.UNUSED]
        self.assertEqual([hex(i) for i in range(len(new)) if new[i] != self.image[i] and not any(a <= i < b for a, b in places)], [])
        self.assertLessEqual(chip.CAPTURE + len(chip.CAPTURE_CODE), 0x330E6)
        self.assertLessEqual(chip.AUX + len(chip.AUX_CODE), 0x284F6)

    def test_refuses(self):
        with self.assertRaises(chip.FirmwareError):
            chip.patch(self.image[:-1] + b"x", {})
        with self.assertRaises(chip.FirmwareError):
            chip.patch(self.image, {1: 2650})


@unittest.skipUnless(IMAGE.exists() and uc, "needs the firmware and unicorn")
class Machine(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.image = IMAGE.read_bytes()
        cls.patched = chip.patch(cls.image, {7: 2630, 8: 2650, 9: 2680})

    def test_no_test_tones_off_channel_1(self):
        """The whole change of channel with its calibration. The original plays tones on every channel."""
        for image, channel, tones in ((self.image, 8, True), (self.patched, 1, True), (self.patched, 8, False), (self.patched, 9, False)):
            with self.subTest(patched=image is self.patched, channel=channel):
                fw = Firmware(image, 1 if channel > 1 else 8)
                fw.call(CHANSPEC_SET, PI, 0x1000 | channel)
                self.assertTrue(fw.finished)
                self.assertEqual(bool(fw.starts), tones)
                self.assertGreater(fw.dc, 0)        # the receiver is calibrated everywhere
        self.assertEqual((fw.radio[85], fw.radio[78], fw.radio[79]), (2680, *chip.pll(2680)))

    def test_no_other_way_to_a_tone(self):
        """The calibration through the firmware's table of functions, and the two routines that play tones, called directly."""
        for start in (struct.unpack_from("<I", self.patched, chip.POINTER[0])[0] & ~1, 0x33826, 0x3380A):
            for channel, tones in ((8, False), (1, True)):
                with self.subTest(hex(start), channel=channel):
                    fw = Firmware(self.patched, channel)
                    fw.call(start, PI, 0x1F0)
                    self.assertTrue(fw.finished)
                    self.assertEqual(bool(fw.starts), tones)
        fw = Firmware(self.patched, 8)
        fw.call(0x2F754, PI, 80, 0xFFFF, 0, stack=(0, 0))       # the player itself
        self.assertEqual((fw.finished, fw.starts), (True, []))

    def request(self, fw, record, first, words, trigger=0, begin=0):
        """Through the firmware's command handler, as the driver sends it."""
        fw.cpu.mem_write(IN, struct.pack("<IIHHbxHHHII8BH", 0, begin, 2, 48, trigger, 4000, 0, 0, record, first, 0, 0, 0, 0, 0, 0, 2, 2, words)
                         .ljust(48, b"\0"))
        code = fw.call(HANDLER, PI, CAPTURE_GET, 0, IN, stack=(48, OUT, 8192))
        self.assertTrue(fw.finished)
        return code, struct.unpack(f"<{words}I", fw.cpu.mem_read(OUT, 4 * words))

    def test_capture(self):
        fw = Firmware(self.patched, 8)
        code, data = self.request(fw, 8192, 0, 2048)
        for first in range(2048, 8192, 2048):
            more = self.request(fw, 0, first, 2048)
            code, data = code | more[0], data + more[1]
        self.assertEqual(code, 0)
        self.assertEqual(data, tuple(i * 2654435761 & 0xFFFFFFFF for i in range(8192)))
        self.assertEqual(fw.phy[0x7D1] & 0x303F, 0x2002)
        self.assertEqual((fw.phy[0x7D0] & 1, fw.phy[0x7D5] & 1, fw.phy[0x7E9]), (0, 0, 0))

    def test_times_give_the_rate(self):
        for rate in (20, 40, 80):
            fw = Firmware(self.patched, 8)
            fw.rate = rate
            self.request(fw, 8192, 0, 1)
            begin, end = self.request(fw, 0, chip.TIMES, 2, trigger=1)[1]
            self.assertAlmostEqual(8192 / (end - begin), rate, delta=0.03 * rate)

    def test_begins_on_time(self):
        for wanted, begins in ((5000, 5000), (0, 1000), (900, 1000), (2**32 - 5, 1000)):       # later, now, past, past
            fw = Firmware(self.patched, 8)
            self.request(fw, 1000, 0, 1, begin=wanted)
            begin, end = self.request(fw, 0, chip.TIMES, 2, trigger=1)[1]
            self.assertAlmostEqual(begin, begins, delta=8)
            self.assertAlmostEqual(end - begin, 1000 / fw.rate, delta=3)        # no recording while it still waits

    def test_registers(self):
        fw = Firmware(self.patched, 1)
        fw.call(TUNE, PI, 8)
        self.assertEqual(self.request(fw, 0, 78, 2, trigger=3)[1], chip.pll(2650))
        fw.phy[0x440] = 0x201
        self.assertEqual(self.request(fw, 0, 0x440, 1, trigger=2)[1], (0x201,))

    def test_never_more_than_fits(self):
        fw = Firmware(self.patched, 8)
        fw.cpu.mem_write(OUT + 8192, b"free")
        fw.cpu.mem_write(IN, struct.pack("<IIHHbxHHHII8BH", 0, 0, 2, 48, 0, 400, 0, 0, 4096, 0, *[0] * 8, 60000).ljust(48, b"\0"))
        self.assertEqual(fw.call(HANDLER, PI, CAPTURE_GET, 0, IN, stack=(48, OUT, 8192)), 0)
        self.assertEqual(bytes(fw.cpu.mem_read(OUT + 8192, 4)), b"free")

    def test_read_memory(self):
        fw = Firmware(self.patched, 1)
        _, words = self.request(fw, 0, chip.TABLE - 2, 33, trigger=1)
        self.assertEqual(struct.pack("<33I", *words)[2:68], self.patched[chip.TABLE:chip.TABLE + 66])

    def test_unused_command(self):
        fw = Firmware(self.patched, 8)
        for command in (0x3BE, 0x3C0, 0x29C):
            self.assertEqual(fw.call(HANDLER, PI, command, 0, IN, stack=(48, OUT, 8192)), -23)


if __name__ == "__main__":
    unittest.main()
