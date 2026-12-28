# SPDX-License-Identifier: AGPL-3.0-or-later
"""Firmware commands through a pretend kernel on a socket pair; the tuning table; the band plan."""

import errno
import socket
import struct
import threading
import unittest
from fractions import Fraction
from pathlib import Path

from pi5scan import bands, driver, fwpatch

IMAGE = Path(__file__).resolve().parent.parent / "firmware/bcmdhd_mfg.bin_blob"


def message(kind, seq, body):
    return struct.pack("<IHHII", 16 + len(body), kind, 0, seq, 0) + body + bytes(-len(body) % 4)


class Kernel(threading.Thread):
    """Answers as nl80211 and brcmfmac's vendor.c do: the reply in parts of a page less 256 bytes, then the ack."""

    def __init__(self, sock, handler, page=4096):
        super().__init__(daemon=True)
        self.sock, self.handler, self.page = sock, handler, page
        self.start()

    def run(self):
        while True:
            try:
                data = self.sock.recv(1 << 17)
            except OSError:     # the test is over
                return
            if not data:
                return
            n, kind, flags, seq, _ = struct.unpack_from("<IHHII", data)
            cmd, _, _ = struct.unpack_from("<BBH", data, 16)
            assert n == len(data) and flags == (0x301 if (kind, cmd) == (35, 5) else 5)
            if flags == 0x301:      # the list of interfaces: a message for each, two in a packet; then "done", no ack
                each = [message(35, seq, b"\7\0\0\0" + driver.attr(1, struct.pack("<I", phy)) + driver.attr(5, struct.pack("<I", kind_)))
                        for phy, kind_ in ((0, 2), (0, 10), (1, 2))]
                self.sock.send(each[0] + each[1])
                self.sock.send(each[2])
                self.sock.send(message(3, seq, bytes(4)))
                continue
            fields = dict(driver.attrs(data[20:]))
            error = 0
            if kind == 16:
                assert cmd == 3 and fields[2] == b"nl80211\0"
                self.sock.send(message(16, seq, b"\1\2\0\0" + driver.attr(2, b"nl80211\0") + driver.attr(1, struct.pack("<H", 35))))
            else:
                assert (kind, cmd) == (35, 103) and struct.unpack("<II", fields[195] + fields[196]) == (0x1018, 1)
                raw = fields[197]
                fw_cmd, size, offset, set_, _ = struct.unpack_from("<IiIII", raw)
                try:
                    reply = self.handler(struct.unpack("<I", fields[3])[0], fw_cmd, raw[offset:], size, set_)
                    for at in range(0, size, self.page - 256):
                        part = reply[at:at + self.page - 256]
                        nested = driver.attr(2, part) + driver.attr(1, struct.pack("<H", len(part)))
                        self.sock.send(message(35, seq, b"\x67\0\0\0" + driver.attr(1, bytes(4)) + driver.attr(197 | 0x8000, nested)))
                except OSError as e:
                    error = e.errno
            self.sock.send(message(2, seq, struct.pack("<i", -error) + data[:16]))


class Commands(unittest.TestCase):
    def chip(self, handler, page=4096):
        ours, theirs = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
        self.addCleanup(theirs.close)
        nl = driver.Netlink(ours)
        self.addCleanup(nl.close)
        Kernel(theirs, handler, page)
        return driver.Chip(7, nl)

    def test_get_long_reply(self):
        want = bytes(range(256)) * 32

        def handler(ifindex, cmd, data, size, set_):
            self.assertEqual((ifindex, cmd, size, set_), (7, driver.WLC_GET_VAR, 8192, 0))
            self.assertEqual(data[:7], b"abc\0xyz")
            return want
        for page in (4096, 16384):
            self.assertEqual(self.chip(handler, page).get("abc", b"xyz"), want)

    def test_interfaces(self):
        chip = self.chip(lambda *_: b"")
        self.assertEqual(chip.nl.interfaces(), [(0, 2), (0, 10), (1, 2)])
        self.assertEqual(chip.nl.interfaces(), [(0, 2), (0, 10), (1, 2)])

    def test_set_and_refusal(self):
        got = []

        def handler(ifindex, cmd, data, size, set_):
            if data.startswith(b"bcmerrorstr"):
                if len(got) > 2:
                    raise OSError(errno.EBADE, "")
                return b"Bad Channel".ljust(size, b"\0")
            got.append((cmd, data, size, set_))
            if data.startswith(b"bad"):
                raise OSError(errno.EBADE, "")
            return bytes(size)
        chip = self.chip(handler)
        chip.set("mpc", 0)
        self.assertEqual(got[-1], (driver.WLC_SET_VAR, b"mpc\0" + bytes(4), 8, 1))
        with self.assertRaisesRegex(driver.DriverError, "refused to set 'bad': Bad Channel"):
            chip.set("bad", 1)
        with self.assertRaisesRegex(driver.DriverError, "refused to get 'bad': Invalid exchange"):     # no reason to be had
            chip.get("bad")
        chip.command(driver.WLC_UP, 0)      # still usable after a refusal
        self.assertEqual(got[-1][0], driver.WLC_UP)
        chip.set_country("XZ")
        self.assertEqual(got[-1], (driver.WLC_SET_VAR, b"country\0XZ\0\0\xff\xff\xff\xffXZ\0\0", 20, 1))


@unittest.skipUnless(IMAGE.exists(), "needs the firmware")
class Table(unittest.TestCase):
    def setUp(self):
        self.image = IMAGE.read_bytes()

    def test_formulas_give_every_original_row(self):
        for row in fwpatch.rows(self.image):
            for i, word in fwpatch.synth_words(row[1]).items():
                self.assertEqual(row[i], word, (row[1], i))

    def test_patch_changes_only_its_rows(self):
        new = fwpatch.patch(self.image, {10: 2628, 11: 2682})
        changed = {i for i, (a, b) in enumerate(zip(self.image, new)) if a != b}
        first = fwpatch.TABLE + (45 + 9) * 52       # 45 rows of 5 GHz channels, then channel 1, ...
        self.assertTrue(changed and min(changed) >= first and max(changed) < first + 104)
        self.assertEqual([r[:2] for r in fwpatch.rows(new)[53:57]], [(9, 2452), (10, 2628), (11, 2682), (12, 2467)])
        # The synthesizer's words are 3 x the frequency over the 37.4 MHz crystal, in 1/2^18
        row = fwpatch.rows(new)[55]
        self.assertAlmostEqual((row[5] << 16 | row[6]) / 2**18 * 37.4 / 3, 2682, places=4)

    def test_exact_frequency_and_long_captures(self):
        new = fwpatch.patch(self.image, {11: Fraction(26463, 10)}, long=True)
        row = fwpatch.rows(new)[55]
        self.assertAlmostEqual((row[5] << 16 | row[6]) / 2**18 * 37.4 / 3, 2646.3, places=4)
        self.assertEqual(row[1], 2646)
        short = fwpatch.patch(self.image, {11: Fraction(26463, 10)})
        self.assertEqual([hex(i + fwpatch.LOAD) for i, (a, b) in enumerate(zip(short, new)) if a != b], ["0x1cf860", "0x1cf8d5"])

    def test_sample_rate_as_measured(self):
        for channel, mhz, tone_step in ((1, 2220, 1.0876), (1, 2300, 1.0498), (11, 2600, 0.9985), (11, 2700, 0.9998), (11, 3000, 0.9985)):
            self.assertAlmostEqual(20e6 / fwpatch.sample_rate(channel, mhz), tone_step, delta=0.003)    # pi5-wifi-sdr, in MHz for 1 MHz
        self.assertEqual([fwpatch.sample_rate(7 + i, m) for i, m in enumerate((2628, 2641, 2655, 2669, 2682))], [20e6 * 961 / 960] * 5)
        self.assertAlmostEqual(fwpatch.sample_rate(11, 2708.2, other=True), 22e6, places=3)

    def test_refuses_other_images_and_places(self):
        with self.assertRaises(fwpatch.FirmwareError):
            fwpatch.patch(self.image[:-1] + b"x", {11: 2682})
        for bad in ({1: 2682}, {12: 2682}, {11: 2100}, {11: 3100}):
            with self.assertRaises(fwpatch.FirmwareError):
                fwpatch.patch(self.image, bad)


class Plan(unittest.TestCase):
    def test_covers_every_carrier_once(self):
        for n in bands.REACHABLE:
            b = bands.BANDS[n]
            seen = [khz for t in bands.plan(b) for khz in range(t.from_khz, t.to_khz + 1, 100)]
            self.assertEqual(sorted(set(seen)), list(range(b.low * 1000 + 700, b.high * 1000 - 699, 100)))
            for t in bands.plan(b):
                self.assertLessEqual(max(t.to_khz - 1000 * t.lo_mhz, 1000 * t.lo_mhz - t.from_khz), bands.HALF_SPAN_KHZ)

    def test_earfcn(self):
        self.assertEqual([bands.earfcn(7, 2620000), bands.earfcn(7, 2655000), bands.earfcn(38, 2595000)], [2750, 3100, 38000])


if __name__ == "__main__":
    unittest.main()
