# SPDX-License-Identifier: AGPL-3.0-or-later
"""The scanner against the firmware's own machine code, run in an ARM emulator: the capture request and the readout,
the table lookup, the resampler setting. Needs the firmware (./pi5-lte-scan firmware) and 'pip install unicorn'."""

import struct
import unittest
from pathlib import Path

from pi5scan import driver, fwpatch

try:
    import unicorn as uc
    from unicorn import arm_const as arm
except ImportError:
    uc = None
IMAGE = Path(__file__).resolve().parent.parent / "firmware/bcmdhd_mfg.bin_blob"

RAM, PI, PHY, SHARED, SHIM, REGS, IOBUF, PARAMS, STACK, END = (
    0x198000, 0x400000, 0x410000, 0x420000, 0x430000, 0x440000, 0x450000, 0x460000, 0x47F000, 0x4F0000)


class Firmware:
    """Its RAM image, with the hardware and the ROM behind it played by Python."""

    def __init__(self, image: bytes, channel: int):
        self.cpu = u = uc.Uc(uc.UC_ARCH_ARM, uc.UC_MODE_THUMB)
        u.mem_map(0, 0xB0000)                       # the ROM: its functions are stubs
        u.mem_write(0, b"\x70\x47" * 0x58000)       # bx lr
        u.mem_map(RAM, 0xC8000)
        u.mem_write(RAM, image)
        u.mem_map(0x400000, 0x100000)
        for at, value in ((PI + 56, SHARED), (PI + 248, PHY), (PI + 252, REGS), (SHARED + 16, SHIM)):
            u.mem_write(at, struct.pack("<I", value))
        u.mem_write(PI + 266, struct.pack("<HHH", 0x1000 | channel, 0, 0x1000))     # chanspec, -, width 20 MHz
        self.phyregs, self.fifo, self.pointer, self.running = {}, 0, 0, False
        self.stubs = {
            0x37E8: self.memset, 0x891C: self.delay, 0x4EEC: self.channel2mhz, 0x4374: self.mul64, 0x4328: self.div64,
            0x1D228C: lambda pi, reg, *_: self.phyregs.get(reg, 0),
            0x1D22A2: lambda pi, reg, value, *_: self.phyregs.__setitem__(reg, value),
            0x1D3816: lambda pi, reg, mask, value: self.phyregs.__setitem__(
                reg, self.phyregs.get(reg, 0) & ~mask | value & mask),
            0x1D839C: self.set_pointer, 0x1D83A2: self.read_word,       # the sample memory's port
            **dict.fromkeys((0x3834, 0x1C2F0C, 0x1D4B0C, 0x1D8330, 0x1D833C, 0x1D8348, 0x1D8354, 0x1C9D18, 0x1CE500,
                             0x19F878),    # power management: a clock for the collector

                            lambda *_: 0)}
        u.hook_add(uc.UC_HOOK_CODE, self.on_code)

    def on_code(self, u, address, _size, _data):
        if address in self.stubs or address < 0xB0000:
            r = [u.reg_read(x) for x in (arm.UC_ARM_REG_R0, arm.UC_ARM_REG_R1, arm.UC_ARM_REG_R2, arm.UC_ARM_REG_R3)]
            if address not in self.stubs:
                raise AssertionError(f"unknown ROM function {address:#x}")
            u.reg_write(arm.UC_ARM_REG_R0, (self.stubs[address](*r) or 0) & 0xFFFFFFFF)
            u.reg_write(arm.UC_ARM_REG_PC, u.reg_read(arm.UC_ARM_REG_LR) | 1)

    def u16(self, at):
        return struct.unpack("<H", self.cpu.mem_read(at, 2))[0]

    def memset(self, at, value, n, _):
        self.cpu.mem_write(at, bytes([value & 255]) * n)
        return at

    def delay(self, us, *_):
        """Time passes: the collector writes 20 samples a microsecond, up to its stop pointer."""
        if self.u16(REGS + 2862) & 5 == 5:
            start = self.u16(REGS + 1362)
            if not self.running:
                self.running, self.pointer = True, start
            self.pointer = min(self.pointer + 20 * us, self.u16(REGS + 1364))
            self.cpu.mem_write(REGS + 1366, struct.pack("<H", self.pointer))

    def channel2mhz(self, channel, factor, *_):     # wf_channel2mhz() of the ROM, as in Broadcom's open sources
        return (2484 if channel == 14 else 2407 + 5 * channel) if factor == 4814 else 5 * channel + factor // 2

    def mul64(self, hi, lo, a, b):
        v = a * b
        self.cpu.mem_write(hi, struct.pack("<I", v >> 32))
        self.cpu.mem_write(lo, struct.pack("<I", v & 0xFFFFFFFF))

    def div64(self, out, hi, lo, by):
        self.cpu.mem_write(out, struct.pack("<I", (hi << 32 | lo) // by))

    def set_pointer(self, _, at, *_r):
        self.fifo = at // 4

    def read_word(self, *_):
        self.fifo += 1
        return self.sample(self.fifo - 1)

    @staticmethod
    def sample(word):
        return word * 2654435761 & 0xFFFFFFFF

    def call(self, address, *args):
        u = self.cpu
        for reg, value in zip((arm.UC_ARM_REG_R0, arm.UC_ARM_REG_R1, arm.UC_ARM_REG_R2, arm.UC_ARM_REG_R3), args):
            u.reg_write(reg, value)
        u.reg_write(arm.UC_ARM_REG_SP, STACK)
        u.reg_write(arm.UC_ARM_REG_LR, END | 1)
        u.emu_start(address | 1, END, count=20_000_000)
        return u.reg_read(arm.UC_ARM_REG_R0)


@unittest.skipUnless(uc and IMAGE.exists(), "needs the firmware and the unicorn emulator")
class OnFirmware(unittest.TestCase):
    def setUp(self):
        self.tunings = {7: 2628, 8: 2641, 9: 2655, 10: 2669, 11: 2682}
        self.image = fwpatch.patch(IMAGE.read_bytes(), self.tunings)

    def snapshot(self, image, us):
        fw = Firmware(image, 11)

        class Chip(driver.Chip):
            def dcmd(self, cmd, data, size, set_):
                name, params = data.split(b"\0", 1)
                handler = {b"sample_collect": 0x1CF178, b"sample_data": 0x1CEDC4}[name]
                fw.cpu.mem_write(PARAMS, params.ljust(64, b"\0"))
                fw.cpu.mem_write(IOBUF, data.ljust(size, b"\0"))
                if fw.call(handler, PI, PARAMS, IOBUF):
                    raise driver.DriverError("refused")
                return bytes(fw.cpu.mem_read(IOBUF, size))

        return Chip(1, None).snapshot(11, us)

    def test_snapshot(self):
        self.assertEqual(self.snapshot(self.image, 800), struct.pack("<16000I", *map(Firmware.sample, range(0x8000, 0x8000 + 16000))))
        with self.assertRaises(driver.DriverError):
            self.snapshot(self.image, 2000)

    def test_long_snapshot(self):
        image = fwpatch.patch(IMAGE.read_bytes(), self.tunings, long=True)
        for us in (800, fwpatch.LONG_US):
            self.assertEqual(self.snapshot(image, us), struct.pack(f"<{20 * us}I", *map(Firmware.sample, range(0x2000, 0x2000 + 20 * us))))

    def test_table_lookup(self):
        """The firmware's lookup finds the new rows, and the old ones where nothing changed."""
        for channel, mhz in {**self.tunings, 6: 2437, 1: 2412, 36: 5180}.items():
            fw = Firmware(self.image, channel)
            self.assertEqual(fw.call(0x1C0180, PI, channel, PARAMS, PARAMS + 4), 1)
            freq, row = struct.unpack("<II", fw.cpu.mem_read(PARAMS, 8))
            self.assertEqual(freq, mhz)
            self.assertEqual(struct.unpack("<HH", fw.cpu.mem_read(row, 4)), (channel, mhz))

    def test_no_periodic_calibration(self):
        """'phy_watchdog 0' is known, and with it the periodic routine (it can play test tones) ends at once."""
        fw = Firmware(self.image, 11)
        fw.cpu.mem_write(PI + 280, b"\1")
        fw.cpu.mem_write(PARAMS, struct.pack("<I", 0))
        fw.cpu.mem_write(STACK, struct.pack("<IIII", 4, IOBUF, 4, 4))
        self.assertEqual(fw.call(0x1D75A0, PI, 2 * 301 + 1, 0, PARAMS), 0)
        self.assertEqual(fw.cpu.mem_read(PI + 280, 1), b"\0")
        fw.phyregs = None       # any access to the radio would fail now
        fw.call(0x1D6108, PI)

    def test_resampler(self):
        """It is set for the channel number's frequency, also with a new row. (Why the rate then stays at 20 MS/s above that
        frequency is not known; see fwpatch.sample_rate().)"""
        for channel in self.tunings:
            fw = Firmware(self.image, channel)
            fw.call(0x1C4490, PI, 0x1000 | channel)
            word = fw.phyregs[423] << 16 | fw.phyregs[422]
            self.assertEqual(word, fwpatch.nominal_mhz(channel) * 3 * 2**24 // 3840)


if __name__ == "__main__":
    unittest.main()
