# SPDX-License-Identifier: AGPL-3.0-or-later
"""The computer's side of the Pico W, against a pretended bridge: what it sends to the chip, and what it makes of the answers."""

import struct
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from pi5scan import cyw43439, driver, pico


class PretendBridge:
    """Answers commands as the firmware does: with a control packet, after an event that nobody asked for."""

    def __init__(self):
        self.answers, self.seen, self.status, self.on = [], [], 0, None

    def ask(self, op, a=0, b=0, c=0, data=b"", seconds=3):
        if op == pico.GET:
            return self.answers.pop(0)
        assert op == pico.SEND and a == len(data) <= 2048        # the real one takes exactly as much as it is told
        length, check, sequence, channel, _, begin = struct.unpack_from("<HHBBBB", data)
        assert (length, length ^ check, channel, begin) == (a, 0xFFFF, 0, 12)
        cmd, size, flags, _ = struct.unpack_from("<IIII", data, 12)
        payload = data[28:length]
        assert size == len(payload)
        self.seen.append((sequence, cmd, bool(flags & 2), payload))
        reply = self.reply(cmd, payload)
        for kind, body in ((1, b"event"), (0, struct.pack("<IIIi", cmd, len(reply), flags, self.status) + reply)):
            n = 14 + len(body)      # a header of 14 this time: the packet says where the rest begins
            self.answers.append(struct.pack("<HHBBBBBBHH", n, n ^ 0xFFFF, 0, kind, 0, 14, 0, 0, 0, 0) + body)
        return b""

    def reply(self, cmd, payload):
        if cmd == driver.WLC_GET_VAR and payload.startswith(b"sample_collect\0"):
            f = driver.COLLECT.unpack_from(payload, 15)
            first, words = f[8], f[-3]
            return struct.pack(f"<{words}I", *range(first, first + words))
        return payload[:4]

    def power(self, on):
        self.on = on

    def close(self):
        self.on = None


class Pico(unittest.TestCase):
    def setUp(self):
        self.bridge = PretendBridge()
        self.chip = pico.Chip(self.bridge)

    def test_commands(self):
        self.chip.set("mpc", 7)
        self.chip.command(driver.WLC_UP, 0)
        self.assertEqual(self.bridge.seen, [(0, driver.WLC_SET_VAR, True, b"mpc\0\7\0\0\0"), (1, driver.WLC_UP, True, bytes(4))])

    def test_refusal(self):
        self.bridge.status = -14
        with self.assertRaisesRegex(driver.DriverError, "refused to set 'mpc': error -14"):
            self.chip.set("mpc", 0)

    def test_record_in_pieces(self):
        data = self.chip.record(8192, (2, 3), begin=12345)
        self.assertEqual(struct.unpack("<8192I", data), tuple(range(8192)))
        asked = [driver.COLLECT.unpack_from(p, 15) for _, _, _, p in self.bridge.seen]
        self.assertEqual([a[7] for a in asked], [8192] + [0] * (len(asked) - 1))        # one recording, many answers
        self.assertEqual({a[1] for a in asked}, {12345})
        self.assertLessEqual(max(len(p) for _, _, _, p in self.bridge.seen), 1400)

    def test_times(self):
        self.chip.look(1, self.chip.TIMES, 2)
        self.assertEqual(driver.COLLECT.unpack_from(self.bridge.seen[0][3], 15)[8], cyw43439.TIMES)

    def test_radio_ends_switched_off(self):
        with mock.patch.object(pico, "ports", lambda: ["port"]), mock.patch.object(pico, "Bridge", lambda _: self.bridge):
            with self.assertRaises(ZeroDivisionError), pico.Radio(lambda _: None):
                raise ZeroDivisionError
        self.assertIsNone(self.bridge.on)
        broken = mock.Mock()
        broken.power.side_effect = pico.PicoError("bad request")
        with mock.patch.object(pico, "ports", lambda: ["port"]), mock.patch.object(pico, "Bridge", side_effect=[broken, self.bridge]):
            with pico.Radio(lambda _: None):
                self.bridge.on = True
        broken.close.assert_called()
        self.assertIsNone(self.bridge.on)       # over a new connection
        with mock.patch.object(pico, "ports", lambda: []), self.assertRaisesRegex(pico.PicoError, "no Pico"):
            pico.Radio().__enter__()

    def test_table_of_channels(self):
        self.bridge.reply = lambda cmd, payload: bytes(4)
        self.chip.load_channels(bytes(range(256)) * 9)
        *parts, asked = [p for _, _, _, p in self.bridge.seen]
        self.assertEqual([struct.unpack_from("<HHI", p, 8) for p in parts], [(0x1002, 2, 1024), (0x1000, 2, 1024), (0x1004, 2, 256)])
        self.assertEqual(b"".join(p[20:20 + struct.unpack_from("<I", p, 12)[0]] for p in parts), bytes(range(256)) * 9)
        self.assertTrue(asked.startswith(b"clmload_status\0"))
        self.bridge.reply = lambda cmd, payload: b"\1\0\0\0"
        with self.assertRaisesRegex(pico.PicoError, "status 1"):
            self.chip.load_channels(b"x")

    def test_files_are_checked(self):
        source = '"NVRAMRev=1" "\\x00"\n"boardrev=2"  "\\x00"\n'
        self.assertEqual(pico.settings(source), b"NVRAMRev=1\0boardrev=2\0\0\0\0\0"[:24])
        firmware = ", ".join(["0x11"] * 512 + ["0x22"] * 3)
        self.assertEqual(pico.channels(f"x[] = {{{firmware}}};\n#define CYW43_WIFI_FW_LEN (500) //\n#define CYW43_CLM_LEN (3)"), b"\x22" * 3)
        with tempfile.TemporaryDirectory() as tmp, mock.patch.object(pico, "SETTINGS", (Path(tmp) / "s", "", "0")):
            (Path(tmp) / "s").write_bytes(b"something else")
            with self.assertRaisesRegex(pico.PicoError, "wrong checksum"):
                pico.prepare(lambda _: None)


if __name__ == "__main__":
    unittest.main()
