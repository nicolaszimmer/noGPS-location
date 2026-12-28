# SPDX-License-Identifier: AGPL-3.0-or-later
"""The log in the Pico's flash (pico/log.c) on a pretended flash whose power fails at any time."""
import contextlib
import ctypes
import http.server
import io
import json
import threading
import random
import re
import socket
import struct
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from pi5scan import __main__ as cli
from pi5scan import logbook, pico, picoscan
from tests.test_pico_scan import PretendChip

SECTOR, SECTORS, SETTINGS = 4096, 256, 2
INT, PTR = ctypes.c_int, ctypes.c_void_p


class Place(ctypes.Structure):
    _fields_ = [("count", ctypes.c_int), ("at", ctypes.c_int)]


class Settings(ctypes.Structure):
    _fields_ = [("every_s", ctypes.c_uint32), ("discover_ms", ctypes.c_uint32), ("carriers", ctypes.c_uint16), ("carrier", ctypes.c_uint16 * 12), ("name", ctypes.c_char * 16), ("full_min", ctypes.c_uint16)]


class Flash(unittest.TestCase):
    def setUp(self):
        cli.build("pico_scan.so")
        self.lib = ctypes.CDLL(str(cli.BUILD / "pico_scan.so"))
        self.lib.log_add.restype = self.lib.log_next.restype = ctypes.c_bool
        self.lib.log_boot.restype = ctypes.c_uint16
        self.left = ctypes.c_int64.in_dll(self.lib, "flash_left")
        self.wrong = ctypes.c_uint32.in_dll(self.lib, "flash_wrong")
        self.new()

    def new(self, byte=0xFF):
        self.lib.flash_new(byte)
        self.lib.log_open()

    def tearDown(self):
        self.assertEqual(self.wrong.value, 0)       # never a one where a zero was, never beside the log

    def add(self, body: bytes, kind=2) -> bool:
        return self.lib.log_add(kind, body, len(body))

    def all(self) -> list[bytes]:
        place, kind, body, size, out = Place(), ctypes.c_int(), ctypes.c_void_p(), ctypes.c_int(), []
        while self.lib.log_next(ctypes.byref(place), ctypes.byref(kind), ctypes.byref(body), ctypes.byref(size)):
            out.append(ctypes.string_at(body.value, size.value))
        return out

    def test_adds_and_reads(self):
        self.assertEqual(self.all(), [])
        said = [bytes([k % 251]) * (k % 241) for k in range(500)]
        self.assertTrue(all(self.add(s) for s in said))
        self.assertEqual(self.all(), said)
        self.lib.log_open()                         # after a start it goes on where it was
        self.assertTrue(self.add(b"more"))
        self.assertEqual(self.all(), said + [b"more"])
        self.assertFalse(self.add(bytes(241)))

    def test_whatever_was_in_the_flash_before(self):
        for byte in (0x00, 0x55):
            self.new(byte)
            self.assertEqual(self.all(), [])
            self.add(b"first")
            self.lib.log_open()
            self.assertEqual(self.all(), [b"first"])

    def test_full(self):
        """The oldest go, 4 KB at a time, and every sector is erased equally often."""
        body, erased = 116, (ctypes.c_uint32 * SECTORS).in_dll(self.lib, "flash_erased")
        fit = (SECTOR - 12) // (body + 4)
        total = fit * (SECTORS - SETTINGS) * 3 + 7
        for k in range(total):
            self.add(k.to_bytes(4, "little") * (body // 4))
        for again in range(2):
            got = [int.from_bytes(b[:4], "little") for b in self.all()]
            self.assertEqual(got, list(range(total - len(got), total)))
            self.assertGreaterEqual(len(got), fit * (SECTORS - SETTINGS - 1))
            self.lib.log_open()
        self.assertEqual({erased[s] for s in range(SETTINGS, SECTORS)} - {2, 3}, set())
        self.assertEqual(self.lib.log_used(), (SECTORS - SETTINGS) * SECTOR)

    def test_power_fails(self):
        """At every single byte: what was there stays, the entry that was being written is there completely or not at all, and it goes on."""
        rng = random.Random(4)
        for before in (0, 1, 30, 68, 69):           # 69 of these fill a sector: also in the middle of beginning a new one
            old = [bytes(rng.randrange(256) for _ in range(55)) for _ in range(before)]
            for cut in range(0, 75):
                self.new()
                for b in old:
                    self.add(b)
                self.left.value = cut
                self.add(b"X" * 55)
                self.left.value = -1
                self.lib.log_open()
                got = self.all()
                self.assertIn(got, (old, old + [b"X" * 55]), (before, cut))
                self.assertTrue(self.add(b"after"))
                self.assertEqual(self.all(), got + [b"after"], (before, cut))

    def test_power_fails_when_the_oldest_go(self):
        """The ring is full, and the power fails while a sector is erased or begun."""
        body = 200
        fit = (SECTOR - 12) // (body + 4)
        for k in range(fit * (SECTORS - SETTINGS)):
            self.add(k.to_bytes(4, "little") * (body // 4))
        full = bytes((ctypes.c_uint8 * (SECTOR * SECTORS)).from_address(self.address()))
        for cut in (0, 1, 5, 2000, 4095, 4096, 4097, 4100, 4107, 4108, 4109, 4200, 4311):
            ctypes.memmove(self.address(), full, len(full))
            self.lib.log_open()
            self.left.value = cut
            self.add(b"new" * 66 + b"  ")
            self.left.value = -1
            self.lib.log_open()
            got = self.all()
            numbers = [int.from_bytes(b[:4], "little") for b in got if not b.startswith(b"new")]
            self.assertEqual(numbers, list(range(numbers[0], fit * (SECTORS - SETTINGS))), cut)
            self.assertLessEqual(numbers[0], fit, cut)
            self.assertTrue(self.add(b"after"))
            self.assertEqual(self.all()[-1], b"after")

    def address(self):
        self.lib.flash_bytes.restype = ctypes.c_void_p
        return self.lib.flash_bytes()

    def test_clear(self):
        """Nothing of the log is left anywhere in the flash; the settings are."""
        self.lib.log_settings_put(ctypes.byref(Settings(every_s=300)))
        for k in range(200):
            self.add(b"secret" * 30)
        self.lib.log_clear()
        self.assertEqual((self.all(), self.lib.log_used()), ([], 0))
        self.assertNotIn(b"secret", ctypes.string_at(self.address(), SECTOR * SECTORS))
        self.add(b"next")
        self.lib.log_open()
        self.assertEqual(self.all(), [b"next"])
        got = Settings()
        self.lib.log_settings_get(ctypes.byref(got))
        self.assertEqual(got.every_s, 300)

    def test_boot(self):
        """The number of the last start is known even when that entry itself is long gone."""
        self.add(bytes(4) + (7).to_bytes(2, "little"), kind=1)
        self.lib.log_open()
        self.assertEqual(self.lib.log_boot(), 7)
        for k in range(20000):
            self.add(b"x" * 100)
        self.lib.log_open()
        self.assertEqual(self.lib.log_boot(), 7)

    def test_settings(self):
        got = Settings(every_s=1)
        self.lib.log_settings_get(ctypes.byref(got))
        self.assertEqual((got.every_s, got.carriers), (0, 0))       # none yet
        for k in range(1, 6):
            self.lib.log_settings_put(ctypes.byref(Settings(every_s=k, carriers=2, name=b"bicycle")))
            self.lib.log_settings_get(ctypes.byref(got))
            self.assertEqual((got.every_s, got.carriers, got.name), (k, 2, b"bicycle"))
        for cut in range(0, 4200, 7):                               # the power fails while they are changed: the old ones or the new ones
            self.lib.log_settings_put(ctypes.byref(Settings(every_s=5)))
            self.left.value = cut
            self.lib.log_settings_put(ctypes.byref(Settings(every_s=6)))
            self.left.value = -1
            self.lib.log_settings_get(ctypes.byref(got))
            self.assertIn(got.every_s, (5, 6))


class Alone:
    """A Pico with its log, and the port to it. Its seconds are 40 millionths too short; the true time is that of the pretended chip."""
    BEGAN = 1_798_200_000.0

    def __init__(self, cells, speaks=()):
        self.speaks = speaks
        self.cells, self.flash, self.us = cells, b"\xff" * (SECTOR * SECTORS), 5e6
        self.truth = []                 # when each observation really began
        self.chip = None
        self.power_on()

    def power_on(self, hung=False):
        """Everything but the flash is new. After hanging the watchdog's memory has the start's number and its seconds."""
        if self.chip:
            self.power_off()
        seconds, boot = (self.seconds(), self.boot) if hung else (0, None)
        self.chip = PretendChip(self.cells, speaks=self.speaks)
        self.lib = self.chip.scan
        self.chip.us = self.us
        self.lib.flash_bytes.restype = ctypes.c_void_p
        self.lib.flash_new(0xFF)
        ctypes.memmove(self.lib.flash_bytes(), self.flash, len(self.flash))
        self.lib.log_boot.restype = ctypes.c_uint16
        self.lib.logger_observe.restype = ctypes.c_char_p
        self.lib.logger_obeys.restype = ctypes.c_bool
        self.lib.log_open()
        self.boot, self.zero = boot or self.lib.log_boot() + 1, self.us - seconds * 1e6 / 1.00004
        self.lib.logger_begin(seconds, self.boot, int(hung))
        self.tell_seconds = ctypes.CFUNCTYPE(ctypes.c_uint32)(self.seconds)

    def power_off(self, seconds=0.0):
        self.us = self.chip.us + 1e6 * seconds
        self.flash = ctypes.string_at(self.lib.flash_bytes(), SECTOR * SECTORS)

    def off_for(self, seconds):
        self.power_off(seconds)
        self.power_on()

    def seconds(self) -> int:
        return int((self.chip.us if self.chip else self.us) / 1e6 * 1.00004 - self.zero / 1e6 * 1.00004)

    def now(self) -> float:
        return self.BEGAN + self.chip.us / 1e6

    def settings(self) -> Settings:
        s = Settings()
        self.lib.log_settings_get(ctypes.byref(s))
        return s

    def observe(self):
        self.truth.append(self.now())
        self.chip.said.clear()
        return self.lib.logger_observe(self.chip.data, ctypes.byref(self.settings()), self.tell_seconds)

    def on_the_way(self, count):
        """As the main program does: an observation every so many seconds"""
        for _ in range(count):
            begun = self.chip.us
            self.observe()
            self.chip.us = max(self.chip.us, begun + 1e6 * self.settings().every_s)

    def ask(self, command, _seconds):
        what, _, words = command.partition(" ")
        self.chip.said.clear()
        if what == "observe":
            assert self.observe() is None
            yield from [*self.chip.said, {"done": what, "ms": 1}]
            return
        wrong = ctypes.c_char_p()
        if not self.lib.logger_obeys(what.encode(), ctypes.create_string_buffer(words.encode()), self.seconds(), ctypes.byref(wrong)):
            raise AssertionError(command)
        if wrong.value:
            raise pico.PicoError(wrong.value.decode())
        yield from [*self.chip.said, {"done": what, "ms": 1}]

    def command(self, *args) -> tuple[str, str]:
        """pi5-lte-scan log ..., on a computer that knows the time"""
        @contextlib.contextmanager
        def connected(_say, _begin, _port):
            yield self
        out, err = io.StringIO(), io.StringIO()
        with mock.patch.object(picoscan, "connected", connected), mock.patch.object(logbook.time, "time", self.now), \
                mock.patch("sys.argv", ["pi5-lte-scan", "log", *args]), contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            cli.main()
        return out.getvalue(), err.getvalue()


HOME = [(2650000, 397, 24.0), (2650000, 251, 14.0)]
AWAY = [(2650000, 25, 24.0)]


class Observing(unittest.TestCase):
    def test_a_day(self):
        """Set up at a computer, unplugged, with two breaks on the way, read at a computer: every time is right, and as uncertain as it has to be."""
        p = Alone(HOME)
        self.assertIn("may be unplugged now", p.command("--start", "300", "2650", "--discover", "0", "--name", "bicycle")[1])
        p.off_for(20)                           # from the computer to the battery
        p.on_the_way(3)
        p.cells = AWAY
        p.off_for(100)                          # a loose contact
        p.on_the_way(2)
        p.off_for(30)                           # back to the computer
        text, _ = p.command("--json")
        said = json.loads(text)
        self.assertEqual(said["device"], "bicycle")
        self.assertEqual([{c["pci"] for c in o["cells"] if "missing" not in c} for o in said["observations"]], [{397, 251}] * 3 + [{25}] * 2)
        self.assertEqual({c["earfcn"] for o in said["observations"] for c in o["cells"]}, {3050})
        for o, true in zip(said["observations"], p.truth, strict=True):
            self.assertLessEqual(o["timestamp"], true + 2)
            self.assertGreaterEqual(o["timestamp_latest"], true - 2)
            # Without power for 150 s in all; and how long it still had power after its last entry nobody knows either
            self.assertLess(o["timestamp_latest"] - o["timestamp"], 150 + 2 * 300 + 10)
        table, log = p.command()
        self.assertEqual(len(re.findall(r"2650\.0/397 .*2650\.0/251 ", table)), 3)
        self.assertEqual(len(re.findall(r"2650\.0/25 ", table)), 2)
        self.assertIn("5 observations", log)
        out, log = p.command("--now")
        self.assertRegex(log, r"2650\.0 MHz  PCI  25 ")
        self.assertIn("6 observations", log)

    def test_begins_where_it_was(self):
        """No carrier in the settings, and without power it forgets: the log's newest observation tells where to begin."""
        p = Alone(HOME)
        p.command("--start", "300", "2650", "--discover", "0")
        self.assertIsNone(p.observe())
        p.command("--start", "300", "--discover", "0", "2630")
        p.off_for(10)
        self.assertIsNone(p.observe())
        found = p.command("--json")[0]
        self.assertEqual({c["pci"] for c in json.loads(found)["observations"][-1]["cells"]}, {397, 251})

    def test_strengths_and_what_is_missing(self):
        p = Alone(HOME)
        p.command("--start", "300", "2650", "--discover", "0")
        p.observe()
        scan = {s["pci"]: s for s in p.chip.said if "snr_db" in s}
        p.chip.air = p.chip.air[:1]             # one falls silent
        p.observe()
        first, second = json.loads(p.command("--json")[0])["observations"]
        strong, weak = first["cells"]
        self.assertEqual((strong["pci"], strong["after_us"], weak["pci"]), (397, 0, 251))
        for cell in (strong, weak):             # just what the scan said, to half a dB and a dB
            self.assertAlmostEqual(cell["snr"], scan[cell["pci"]]["snr_db"], delta=0.31)
            self.assertAlmostEqual(cell["level"], scan[cell["pci"]]["level_db"], delta=0.56)
        self.assertEqual([c["pci"] for c in second["cells"] if "missing" not in c], [397])
        self.assertEqual([c for c in second["cells"] if "missing" in c], [{"earfcn": 3050, "pci": 251, "missing": True}])

    def test_battery(self):
        """What its board measures during an observation, and now, while the computer charges it"""
        p = Alone(HOME)
        mv, tenth_ma = (ctypes.c_int.in_dll(p.lib, name) for name in ("battery_mv", "battery_tenth_ma"))
        p.command("--start", "300", "2650", "--discover", "0")
        p.observe()
        mv.value, tenth_ma.value = 3904, -853
        p.observe()
        mv.value, tenth_ma.value = 4112, 4500
        said = json.loads(p.command("--json")[0])
        self.assertEqual((said["battery_mv"], said["battery_ma"]), (4112, 450))
        without, with_ = said["observations"]
        self.assertNotIn("battery_mv", without)
        self.assertEqual((with_["battery_mv"], with_["battery_ma"]), (3904, -85.3))
        self.assertEqual({c["pci"] for c in with_["cells"]}, {397, 251})
        out, log = p.command()
        self.assertEqual(out.count("[3.90 V, 85 mA out of the battery]"), 1)
        self.assertIn("now: 4.11 V, 450 mA into the battery", log)

    def test_usage(self):
        """Energy for an observation, for one that says where it was, and the time a battery lasts"""
        named, silent, charged = {"plmn": "999-01"}, {"pci": 3}, {"battery_ma": 300.0}
        seen = [logbook.Entry(logbook.SEEN, 1, 300 * k, {"took_s": 60.0, "battery_mv": 4000, "battery_ma": -90.0, "cells": [named if k % 2 else silent]}) for k in range(4)]
        rest = logbook.decode(logbook.RESTED, struct.pack("<IHHhH", 900, 1, 3990, -20, 240))
        self.assertEqual((rest.boot, rest.seconds, rest.said), (1, 900, {"battery_mv": 3990, "battery_ma": -2.0, "slept_s": 240}))
        u = logbook.usage([*seen, rest, logbook.Entry(logbook.SEEN, 1, 5000, seen[0].said | charged)], 300)
        self.assertEqual(u["observations"], 4)
        for key, value in {"mah_each": 1.5, "joule_each": 21.6, "mah_each_named": 3.0, "ma": 90, "asleep_ma": 2, "mean_ma": (60 * 90 + 240 * 2) / 300}.items():
            self.assertAlmostEqual(u[key], value, msg=key)
        self.assertEqual(logbook.in_words(u, 300), "battery: 1.50 mAh or 22 J for an observation (60 s at 90 mA, mean of 4), 3.00 mAh for each with a cell's identity; "
                         "asleep about 2 mA. One every 300 s takes 19.6 mA: 1000 mAh would last 51 h")
        self.assertIsNone(logbook.usage(seen[:2] + [rest], 300))
        self.assertNotIn("asleep_ma", logbook.usage(seen, 300))

    def test_as_many_cells_as_fit(self):
        body = struct.pack("<IHHHBBHh", 7, 1, 99, 1000, 0, 28, 3700, -900) + struct.pack("<HHbBH", 26500, 397, -4, 150, 12) * 28
        self.assertEqual(len(body), 240)
        self.assertEqual(len(logbook.decode(logbook.SEEN, body).said["cells"]), 28)

    def test_trouble_and_hanging(self):
        p = Alone(HOME)
        p.command("--start", "300", "2650")
        p.chip.refuse = b"mpc"
        self.assertEqual(p.observe(), b"the firmware refuses: error -14")
        p.chip.us += 1000e6
        p.power_off()
        p.power_on(hung=True)                   # its time goes on: no uncertainty
        out, _ = p.command()
        self.assertRegex(out, r"trouble: the firmware refuses: error -14\n.*\d\d:\d\d:\d\d +started anew, as it did not come to an end\n")
        self.assertNotIn(" to ", out.replace("come to", ""))

    def test_clear_stop_and_wrong_words(self):
        p = Alone(HOME)
        p.command("--start", "300", "2650", "--discover", "0")
        p.observe()
        self.assertIn("1 observation;", p.command("--clear")[1])
        out, log = p.command()
        self.assertIn("0 observations", log)
        self.assertIn("it has been erased", out)
        boot = p.boot
        p.off_for(5)
        self.assertEqual(p.boot, boot + 1)          # it goes on counting its starts
        p.command("--stop")
        self.assertEqual((p.settings().every_s, list(p.settings().carrier[:1])), (0, [26500]))      # the rest stays
        for args in (("--start", "10"), ("--start", "300", "--name", "two words")):
            with self.assertRaises(SystemExit):
                p.command(*args)


class Named(unittest.TestCase):
    def reads(self, p):
        self.assertIsNone(p.observe())
        return {s["pci"]: s["message"] for s in p.chip.said if "message" in s}

    def test_reads_each_cell_once(self):
        """And then knows it, as long as it is heard again and again. One without a SIB1 is asked less and less often."""
        p = Alone([(2650000, 397, 70.0), (2650000, 251, 50.0, 1200)], speaks={397})
        p.command("--start", "300", "2650", "--discover", "0", "--full", "0")
        asked = []
        for _ in range(4):
            begun = p.chip.us
            asked.append(self.reads(p))
            p.chip.us = begun + 300e6
        self.assertEqual(asked, [{397: "read", 251: "no SIB1"}, {251: "no SIB1"}, {}, {251: "no SIB1"}])
        said = json.loads(p.command("--json")[0])["observations"]
        for o in said:
            cells = {c["pci"]: c for c in o["cells"]}
            self.assertEqual((cells[397]["plmn"], cells[397]["tac"], cells[397]["cell_id"]), ("999-01", 1234, 56789 * 256 + 12))
            self.assertNotIn("cell_id", cells[251])
            self.assertNotIn("known", cells[397])
        self.assertRegex(p.command()[0], r"2650\.0/397 999-01 [+-]\d+ dB")

    def test_short_looks(self):
        """While a cell with a known identity stays, only a look at that; all of it when it is gone, or after a while. 397 and 88 have a message, 251 is stronger and has none."""
        p = Alone([(2650000, 397, 70.0), (2650000, 251, 50.0, 1200)], speaks={397, 88})
        p.command("--start", "300", "2650", "--discover", "5", "--full", "20")
        self.assertEqual(p.settings().full_min, 20)
        took = []
        for k in range(9):
            if k == 6:
                p.chip.air = PretendChip([(2650000, 88, 70.0)], speaks={88}, seed=3).air
            begun = p.chip.us
            self.reads(p)
            took.append((p.chip.us - begun) / 1e6)
            p.chip.us = begun + 300e6
        said = json.loads(p.command("--json")[0])["observations"]
        # 251 is tried twice first; then 20 minutes with short looks; then all again; at another place all of it at once
        self.assertEqual("".join(".b"["brief" in o] for o in said), "..bbb..bb")
        self.assertLess(sum(took[2:5]) / 3, 0.6 * (took[0] + took[1] + took[5]) / 3)
        names = [[c["cell_id"] for c in o["cells"] if "cell_id" in c] for o in said]
        self.assertEqual(names[:6], [[56789 * 256 + 12]] * 6)
        self.assertEqual(names[6:], [names[6]] * 3)
        self.assertNotIn(names[6], ([], names[0]))
        self.assertEqual([o.get("moved", False) for o in said], [False] * 6 + [True] + [False] * 2)
        self.assertTrue(all(397 in [c["pci"] for c in o["cells"]] for o in said[2:5]))
        self.assertIn("(a short look)", p.command()[0])

    def test_always_all_of_it(self):
        """If one wants to, and with settings from a version that knew no short looks"""
        p = Alone([(2650000, 397, 70.0)], speaks={397})
        p.command("--start", "300", "2650", "--discover", "0", "--full", "0")
        for _ in range(3):
            self.assertIsNone(p.observe())
        self.assertNotIn("brief", p.command("--json")[0])

    def test_upload(self):
        """To a server, with the device's own key; erased only after that has worked"""
        got, answers = [], [200, 401]

        class Server(http.server.BaseHTTPRequestHandler):
            def do_POST(self):
                body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
                got.append((self.path, self.headers["Authorization"], body))
                self.send_response(answers.pop(0))
                self.end_headers()
                self.wfile.write(json.dumps({"stored": len(body["observations"]), "without_time": 0}).encode())

            def log_message(self, *_):
                pass
        server = http.server.HTTPServer(("127.0.0.1", 0), Server)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        self.addCleanup(server.server_close)
        self.addCleanup(server.shutdown)
        url = f"http://127.0.0.1:{server.server_port}/"
        p = Alone([(2650000, 397, 70.0)], speaks={397})
        p.command("--start", "300", "2650", "--discover", "0", "--name", "bicycle")
        p.observe()
        with tempfile.TemporaryDirectory() as tmp, mock.patch.object(logbook, "KEYS", Path(tmp)):
            for wrong in ("http://example.com", url):       # not encrypted; no key
                self.assertRaises(SystemExit, p.command, "--upload", wrong, "--clear")
            key = Path(tmp, "bicycle.key")
            key.write_text("secret\n")
            key.chmod(0o644)
            self.assertRaises(SystemExit, p.command, "--upload", url)
            key.chmod(0o600)
            self.assertIn("1 observation uploaded", p.command("--upload", url)[1])
            self.assertRaises(SystemExit, p.command, "--upload", url, "--clear")
        self.assertIn("1 observation;", p.command()[1])
        (path, auth, body), _ = got
        self.assertEqual((path, auth, body["device"]), ("/api/observations", "Bearer secret", "bicycle"))
        self.assertEqual(body["observations"][0]["cells"][0]["cell_id"], 56789 * 256 + 12)
        self.assertIsInstance(body["observations"][0]["timestamp"], int)

    def test_not_for_ever(self):
        """After a long break the same number may be another cell's: it is read again. Without power it forgets, but the log does not."""
        p = Alone([(2650000, 397, 70.0)], speaks={397})
        p.command("--start", "300", "2650", "--discover", "0")
        self.assertEqual(self.reads(p), {397: "read"})
        p.chip.us += 7200e6
        self.assertEqual(self.reads(p), {397: "read"})
        p.off_for(10)
        p.chip.refuse = b"sample_collect"
        self.assertIsNotNone(p.observe())
        p.chip.refuse = None
        self.assertEqual(self.reads(p), {397: "read"})
        self.assertEqual([c["cell_id"] for o in json.loads(p.command("--json")[0])["observations"] for c in o["cells"]], [56789 * 256 + 12] * 3)

    def test_trouble_while_reading(self):
        """What was heard is in the log all the same"""
        p = Alone([(2650000, 397, 70.0)], speaks={397})
        p.command("--start", "300", "2650", "--discover", "0")
        boot = p.chip.boot
        p.chip.boot = lambda: (boot(), p.chip.ram.__setitem__(slice(p.chip.table_at, p.chip.table_at + 924), bytes(924)), setattr(p.chip, "blank", True))
        self.assertIsNone(p.observe())
        out, _ = p.command()
        self.assertIn("trouble: the firmware's table of channels is nowhe", out)
        self.assertIn("2650.0/397", out)


class ItsOwnUpload(unittest.TestCase):
    """The Pico hands its log over by itself (pico/upload.c), without the computer and its pi5scan/logbook.py: to a server that keeps the pretended time, without encryption"""

    def setUp(self):
        self.got, self.answers, self.chunked = [], [], False
        test = self

        class Server(http.server.BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def date_time_string(self, timestamp=None):
                return super().date_time_string(test.p.now())

            def do_HEAD(self):
                self.send_response(200)
                self.send_header("Content-Length", "1234")
                self.end_headers()

            def do_POST(self):
                test.got.append((self.path, self.headers["Authorization"], json.loads(self.rfile.read(int(self.headers["Content-Length"])))))
                self.send_response(test.answers.pop(0) if test.answers else 200)
                said = b'{"stored":1,"without_time":0}'
                self.send_header(*(("Transfer-Encoding", "chunked") if test.chunked else ("Content-Length", str(len(said)))))
                self.end_headers()
                self.wfile.write(b"%x\r\n%s\r\n0\r\n\r\n" % (len(said), said) if test.chunked else said)

            def log_message(self, *_):
                pass
        self.server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Server)
        threading.Thread(target=self.server.serve_forever, daemon=True).start()
        self.addCleanup(self.server.server_close)
        self.addCleanup(self.server.shutdown)

    def upload(self, p, deaf=False):
        """What went wrong, and how many it sent"""
        self.p, way = p, []

        def close():
            for s in way:
                s.close()
            way.clear()

        def receive(to, most):
            some = way[0].recv(min(most, 700))
            ctypes.memmove(to, some, len(some))
            return len(some)
        kinds = (ctypes.CFUNCTYPE(ctypes.c_char_p, ctypes.c_char_p), ctypes.CFUNCTYPE(INT, PTR, INT), ctypes.CFUNCTYPE(INT, PTR, INT), ctypes.CFUNCTYPE(None))
        functions = (lambda host: b"wifi: no such server" if deaf else way.append(socket.create_connection(self.server.server_address, 5)),
                     lambda data, n: way[0].sendall(ctypes.string_at(data, n)) is None, receive, close)
        self.keep = [kind(f) for kind, f in zip(kinds, functions)]
        p.lib.host_way((PTR * 4)(*(ctypes.cast(f, PTR) for f in self.keep)))
        p.lib.host_upload.restype = ctypes.c_char_p
        sent = INT()
        return p.lib.host_upload(b"bicycle", p.tell_seconds, ctypes.byref(sent)), sent.value

    def set_up(self, p):
        for what, text in (("ssid", "At home & more"), ("password", "a secret, with spaces"), ("host", "example.org"), ("key", "k" * 43)):
            list(p.ask(f"wifi {what} {text.encode().hex()}", 1))
        list(p.ask("wifi save DE 60", 1))

    def compare(self, theirs, ours):
        """The same as the computer would have sent, but for what no server wants, and rounding"""
        self.assertEqual(len(theirs), len(ours))
        for a, b in zip(theirs, ours):
            for k in ("timestamp", "timestamp_latest"):
                x, y = a.pop(k), b.pop(k)
                self.assertEqual(x is None, y is None, (k, x, y))
                self.assertAlmostEqual(x or 0, y or 0, delta=3)
            b["cells"] = [{k: v for k, v in c.items() if k != "level"} for c in b["cells"]]
            self.assertEqual(a, b)

    def test_the_same_as_from_the_computer(self):
        p = Alone([(2650000, 397, 70.0), (2650000, 251, 50.0, 1200)], speaks={397})
        mv, tenth_ma = (ctypes.c_int.in_dll(p.lib, name) for name in ("battery_mv", "battery_tenth_ma"))
        self.assertEqual(self.upload(p), (b"wifi: no network is set", 0))
        self.set_up(p)
        p.command("--start", "300", "2650", "--discover", "0", "--full", "0", "--name", "bicycle")
        p.observe()
        p.off_for(1000)
        p.observe()                             # when, nobody has told this start; the next one will only say: not later
        p.off_for(500)
        self.set_up(p)
        mv, tenth_ma = (ctypes.c_int.in_dll(p.lib, name) for name in ("battery_mv", "battery_tenth_ma"))
        mv.value, tenth_ma.value = 3904, -853
        p.chip.air = p.chip.air[:1]
        p.observe()
        self.assertEqual(p.lib.upload_waiting(), 3)
        self.assertEqual(self.upload(p), (None, 3))
        (path, auth, body), = self.got
        self.assertEqual((path, auth, body["device"]), ("/api/observations", "Bearer " + "k" * 43, "bicycle"))
        self.assertEqual([c["cell_id"] for c in body["observations"][0]["cells"] if "cell_id" in c], [56789 * 256 + 12])
        self.compare(body["observations"], json.loads(p.command("--json")[0])["observations"])
        # And never again; what comes later alone
        self.assertEqual((self.upload(p), len(self.got), p.lib.upload_waiting()), ((None, 0), 1, 0))
        p.observe()
        self.assertEqual((self.upload(p), len(self.got)), ((None, 1), 2))
        self.compare(self.got[1][2]["observations"], json.loads(p.command("--json")[0])["observations"][3:])

    def test_many_and_troubles(self):
        """In parts; what the server has not confirmed is sent again"""
        p = Alone([(2650000, 397, 70.0)])
        self.set_up(p)
        for k in range(100):
            cells = b"".join(struct.pack("<HHbBH", 26500, 397 - j, -3 + j, 150, 100 * j) for j in range(k % 28))
            body = struct.pack("<IHHHBBHh", 300 * k, p.boot, 99, 1000, 0, k % 28, 3700, -905) + cells
            self.assertTrue(p.lib.log_add(logbook.SEEN, body, len(body)))
        self.assertEqual(self.upload(p, deaf=True), (b"wifi: no such server", 0))
        self.answers[:] = [200, 200, 500]
        wrong, first = self.upload(p)
        self.assertEqual(wrong, b"wifi: the server refuses: 500")
        self.assertGreater(first, 40)
        self.assertEqual(p.lib.upload_waiting(), 100 - first)
        self.chunked = True
        self.assertEqual(self.upload(p), (None, 100 - first))
        sent = [o["seconds"] for (_, _, body), ok in zip(self.got, [1, 1, 0] + [1] * 99) if ok for o in body["observations"]]
        self.assertEqual(sent, [300 * k for k in range(100)])
        self.compare([o for (_, _, body), ok in zip(self.got, [1, 1, 0] + [1] * 99) if ok for o in body["observations"]], json.loads(p.command("--json")[0])["observations"])

    def test_from_the_command_line(self):
        """log --wifi and --send: the key comes from its file, the password from the keyboard, and neither is ever shown"""
        p = Alone([(2650000, 397, 70.0)], speaks={397})
        p.command("--start", "300", "2650", "--discover", "0", "--name", "bicycle")
        p.observe()
        asks, results = p.ask, []

        def ask(command, seconds):
            if command == "send":           # the main program restarts for this
                wrong, _ = self.upload(p, deaf=len(results) == 0)
                results.append(wrong)
                if wrong:
                    p.lib.logger_trouble(wrong, p.seconds())
                return iter([{"done": "send", "ms": 0}])
            return asks(command, seconds)
        p.ask, p.close = ask, lambda: None
        with tempfile.TemporaryDirectory() as tmp, mock.patch.object(logbook, "KEYS", Path(tmp)), mock.patch.object(logbook.time, "sleep"), \
                mock.patch("builtins.input", lambda _: "At home & more"), mock.patch.object(logbook.getpass, "getpass", lambda _: "a secret, with spaces"):
            self.assertRaises(SystemExit, p.command, "--wifi", "https://example.org")          # no key
            key = Path(tmp, "bicycle.key")
            key.write_text("k" * 43 + "\n")
            key.chmod(0o600)
            for wrong in (("http://example.org",), ("https://example.org/path",), ("https://example.org", "--country", "Germany")):
                self.assertRaises(SystemExit, p.command, "--wifi", *wrong)
            said = "".join(p.command("--wifi", "https://example.org"))
            self.assertIn("every 60 minutes", said)
            with self.assertRaisesRegex(SystemExit, "no such server"):
                p.command("--send")
            said += "".join(p.command("--send"))
            self.assertIn("uploaded; 0 observations are left", said)
            said += "".join(p.command())
        self.assertIn("uploaded by the Pico itself", said)
        self.assertNotRegex(said, "secret|kkkk")
        self.assertEqual(self.got[0][1], "Bearer " + "k" * 43)
        p.command("--wifi-off")
        self.assertFalse(list(p.ask("wifi", 1))[0]["wifi"])

    def test_settings(self):
        p = Alone([])
        self.set_up(p)
        said = list(p.ask("wifi", 1))[0]
        self.assertEqual(said, {"wifi": True, "host": "example.org", "every_min": 60, "waiting": 0})
        self.assertNotIn("secret", json.dumps(said))
        for bad in ("wifi ssid " + "41" * 33, "wifi ssid 4", "wifi ssid 00", "wifi save DE 60", "wifi colour 41"):
            self.assertRaises(pico.PicoError, lambda bad=bad: list(p.ask(bad, 1)))
        list(p.ask("wifi off", 1))
        self.assertFalse(list(p.ask("wifi", 1))[0]["wifi"])
        self.assertEqual(ctypes.c_uint32.in_dll(p.lib, "flash_wrong").value, 0)


class Nowhere(unittest.TestCase):
    def test_where_there_is_nothing(self):
        """Without a carrier to begin with it goes through the whole band, but not every time"""
        p = Alone([])
        p.command("--start", "300", "--discover", "0")
        self.assertIsNone(p.observe())
        self.assertIsNone(p.observe())
        first, second = (o["took_s"] for o in json.loads(p.command("--json")[0])["observations"])
        self.assertGreater(first, 100)
        self.assertLess(second, 15)


class Which(unittest.TestCase):
    def test_on_a_mac(self):
        with mock.patch.object(pico.sys, "platform", "darwin"), mock.patch.object(pico.Path, "glob", lambda self, what: [self / what.replace("*", "1101")]):
            self.assertEqual(pico.ports(), ["/dev/cu.usbmodem1101"])

    def test_several_picos(self):
        """It never takes just any: another one may be busy"""
        with tempfile.TemporaryDirectory() as tmp:
            one, two = (str(Path(tmp, f"usb-Raspberry_Pi_Pico_{name}-if00")) for name in ("E661A", "E661B"))
            for found, port, right in (([one], None, one), ([one, two], "E661B", two), ([one, two], None, None), ([one, two], "E661", None),
                                       ([one, two], "nowhere", None), ([], None, None), ([], "E661A", None)):
                with mock.patch.object(pico, "ports", return_value=found):
                    if right:
                        self.assertEqual(pico.choose(port), right)
                    else:
                        self.assertRaises(pico.PicoError, pico.choose, port)


class Times(unittest.TestCase):
    def test_dates(self):
        def e(boot, seconds, unix=None):
            return logbook.Entry(logbook.CLOCK if unix else logbook.SEEN, boot, seconds, {"unix": unix} if unix else {})
        t = 1_798_200_000
        entries = logbook.date([e(1, 5), e(2, 10, t), e(2, 100), e(3, 0), e(3, 50), e(4, 7), e(5, 20, t + 1000), e(6, 3)])
        spans = [(x.earliest and x.earliest - t, x.latest and x.latest - t) for x in entries]
        self.assertEqual(spans, [
            (None, -10),                # before the first known time: only not later than the next start
            (0, 0), (90, 90),
            (90, 923), (140, 973),      # start 3 had at least 50 s, start 4 at least 7 s before start 5 began at 980
            (147, 980),
            (1000, 1000),
            (1003, None)])              # after the last known time: only not earlier

    def test_clock_that_is_wrong(self):
        """Told twice in one start, 10 s apart from what it counted: what is between is moved by its share."""
        t = 1_798_200_000
        def e(seconds, unix=None):
            return logbook.Entry(logbook.CLOCK if unix else logbook.SEEN, 1, seconds, {"unix": unix} if unix else {})
        entries = logbook.date([e(0, t), e(50_000), e(100_000, t + 100_010)])
        self.assertEqual(entries[1].earliest, t + 50_005)

    def test_unknown_kinds_are_left_out(self):
        self.assertIsNone(logbook.decode(9, bytes(20)))
        self.assertIsNone(logbook.decode(2, b"abc"))


if __name__ == "__main__":
    unittest.main()
