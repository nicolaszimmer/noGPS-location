# SPDX-License-Identifier: AGPL-3.0-or-later
"""The Pico W on a USB port: its Wi-Fi chip (CYW43439) through the program in pico/. That one only passes on registers, memory and packets; the
chip's firmware is sent and started from here, and its commands are packed here. So the Pico's flash holds nothing of the chip's maker."""

import fcntl
import hashlib
import os
import re
import select
import struct
import sys
import termios
import time
import urllib.request
from pathlib import Path

from . import cyw43439, driver

HELLO, POWER, REG_READ, REG_WRITE, MEM_READ, MEM_WRITE, SEND, GET, WAIT = range(9)
ERRORS = {1: "bad request", 2: "the Wi-Fi chip does not answer", 3: "timeout", 4: "broken packet"}
NAME = b"pi5-lte-scan bridge 1"
BUS, INSIDE = 0, 1 << 28        # the functions of the bus: its own registers, those of the way to the chip's inside
STATUS, INTERRUPT = BUS | 8, BUS | 4
WATERMARK, CLOCKS, PULLS, WAKE, SLEEP = (INSIDE | a for a in (0x10008, 0x1000E, 0x1000F, 0x1001E, 0x1001F))
ARM, RAM = 0x18103000, 0x18104000       # wrappers of the processor's and the memory's core
RAM_SIZE = 512 * 1024

# From the driver that the Pico SDK uses: the board's settings, and the table of channels allowed by country, which this firmware lacks
SOURCE = "https://raw.githubusercontent.com/georgerobotics/cyw43-driver/c1075d4bc440422cf2b2fd12c64a1f53f77660ee/firmware/"
FIRMWARE = Path(__file__).resolve().parent.parent / "firmware"
SETTINGS = (FIRMWARE / "picow-settings.bin", "wifi_nvram_43439.h", "4e85b562cdc6b3914b7bf73a2a62faf484c1ad0673a15ad607134b29e4554954")
CHANNELS = (FIRMWARE / "picow-channels.bin", "w43439A0_7_95_49_00_combined.h", "e712b3d218e8b1e2747b092e03b8b0afcb8c8c8e355d2a4a0d47b493800f3f89")


class PicoError(driver.DriverError):
    pass


def ports() -> list[str]:
    """Serial ports of Picos that run a program with USB"""
    if sys.platform == "darwin":        # a Mac does not tell in the name what it is; 'hello' does
        return sorted(str(p) for p in Path("/dev").glob("cu.usbmodem*"))
    return sorted(str(p) for p in Path("/dev/serial/by-id").glob("usb-Raspberry_Pi_Pico*"))


def choose(port: str | None = None) -> str:
    """The Pico to talk to. With several it does not guess: another one may be busy with something."""
    found = ports()
    if port:
        fits = [p for p in found if port in p] or ([port] if Path(port).exists() else [])
        if len(fits) == 1:
            return fits[0]
        raise PicoError(f"--port {port}: " + (f"fits {len(fits)} Picos" if fits else "no such Pico on USB"))
    if len(found) > 1:
        raise PicoError("several Picos on USB; choose one with --port and a part of its name:\n  " + "\n  ".join(found))
    if not found:
        raise PicoError("no Pico with the program from pico/ on USB (see the README)")
    return found[0]


def connect(port: str) -> int:
    fd = os.open(port, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    try:
        fcntl.ioctl(fd, termios.TIOCEXCL)
        mode = termios.tcgetattr(fd)
        mode[0] = mode[1] = mode[3] = 0                             # nothing translated, no echo
        mode[2] = termios.CS8 | termios.CREAD | termios.CLOCAL | termios.HUPCL       # the Pico sees when the port is closed
        mode[6][termios.VMIN], mode[6][termios.VTIME] = 0, 0
        termios.tcsetattr(fd, termios.TCSANOW, mode)
    except BaseException:
        os.close(fd)
        raise
    return fd


def settings(source: str) -> bytes:
    """The board's settings ("NVRAM") from the driver's C file, as the chip wants them"""
    lines = [m[1] for m in re.finditer(r'^\s*"([^"\\]+)"\s+"\\x00"', source, re.M)]
    out = b"".join(line.encode() + b"\0" for line in lines) + b"\0\0"
    return out + bytes(-len(out) % 4)


def channels(source: str) -> bytes:
    """The table that follows the normal firmware in the driver's C file, from the next multiple of 512 on"""
    sizes = [re.search(rf"#define CYW43_{name}_LEN \((\d+)\)", source) for name in ("WIFI_FW", "CLM")]
    if None in sizes or "{" not in source:
        return b""
    firmware, table = (int(m[1]) for m in sizes)
    data = bytes(int(x, 16) for x in re.findall(r"0x([0-9a-fA-F]{2})\b", source[source.index("{"):]))
    return data[-(-firmware // 512) * 512:][:table]


def prepare(say) -> None:
    """Both files, downloaded once; what is kept has the known checksum"""
    for (path, name, checksum), take in ((SETTINGS, settings), (CHANNELS, channels)):
        if not path.exists():
            say(f"downloading {SOURCE + name}")
            with urllib.request.urlopen(SOURCE + name, timeout=60) as r:
                data = take(r.read().decode())
            path.parent.mkdir(exist_ok=True)
            path.write_bytes(data)
        if hashlib.sha256(path.read_bytes()).hexdigest() != checksum:
            path.unlink()
            raise PicoError(f"{path.name} is not the known one (wrong checksum)")


class Bridge:
    """The program on the Pico. Several operations may be on their way at once; the answers come in order."""

    def __init__(self, port: str):
        self.fd = connect(port)
        try:
            time.sleep(0.6)             # it forgets what an earlier program left half said
            termios.tcflush(self.fd, termios.TCIOFLUSH)
            name = self.ask(HELLO)
            if name != NAME:
                raise PicoError(f"the Pico runs another program: {name[:40]!r}")
        except BaseException:
            self.close()
            raise

    def close(self) -> None:
        if self.fd >= 0:
            os.close(self.fd)
            self.fd = -1

    def _move(self, out: memoryview, want: int, seconds: float) -> bytes:
        """Sends and receives at the same time: neither side's buffers hold everything"""
        got, end = bytearray(), time.monotonic() + seconds
        while out or len(got) < want:
            r, w, _ = select.select([self.fd], [self.fd] if out else [], [], max(0, end - time.monotonic()))
            if not r and not w:
                raise PicoError("the Pico does not answer")
            if w:
                out = out[os.write(self.fd, out[:4096]):]
            if r:
                got += os.read(self.fd, min(65536, max(1, want - len(got))))
                end = max(end, time.monotonic() + 1)
        return bytes(got)

    def ask(self, op: int, a: int = 0, b: int = 0, c: int = 0, data: bytes = b"", seconds: float = 3) -> bytes:
        head = self._move(memoryview(struct.pack("<4I", op, a & 0xFFFFFFFF, b, c) + data), 8, seconds)
        error, length = struct.unpack("<II", head)
        if error not in ERRORS and error or length > 1 << 24:
            raise PicoError("the Pico's answer makes no sense")
        answer = self._move(memoryview(b""), length, seconds)
        if error:
            raise PicoError(ERRORS[error])
        return answer

    def power(self, on: bool) -> None:
        self.ask(POWER, int(on))

    def reg(self, address: int, size: int = 1) -> int:
        return struct.unpack("<I", self.ask(REG_READ, address, size))[0] & (1 << 8 * size) - 1

    def set_reg(self, address: int, value: int, size: int = 1) -> None:
        self.ask(REG_WRITE, address, size, value)

    def read(self, address: int, size: int) -> bytes:
        """The chip's memory"""
        return b"".join(self.ask(MEM_READ, address + at, min(65536, size - at)) for at in range(0, size, 65536))

    def write(self, address: int, data: bytes) -> None:
        for at in range(0, len(data), 16384):
            part = data[at:at + 16384]
            self.ask(MEM_WRITE, address + at, len(part), data=part)

    def word(self, address: int) -> int:
        return struct.unpack("<I", self.read(address, 4))[0]


class Chip(driver.Chip):
    """The firmware's commands through the bridge"""
    PIECE, TIMES, AHEAD = 320, cyw43439.TIMES, 12000        # a packet holds some 1500 bytes; the way over USB takes a while

    def __init__(self, bridge: Bridge):
        self.bridge, self.sent, self.number = bridge, 0, 0

    def start(self, image: bytes, board: bytes) -> None:
        """Switches the chip on and starts it with this firmware and the board's settings"""
        b = self.bridge
        b.power(True)
        self.sent = self.number = 0
        b.set_reg(CLOCKS, 0x08)         # the crystal's clock, please
        self._until(lambda: b.reg(CLOCKS) & 0x40, "the crystal's clock")
        b.set_reg(CLOCKS, 0)
        for core in (ARM, RAM):
            if not b.word(core + 0x800) & 1:
                raise PicoError("the chip's processor already runs")
        self._run(RAM)
        b.write(0x18004010, struct.pack("<I", 3))       # the upper memory where it belongs
        b.write(0x18004044, struct.pack("<I", 0))
        image += bytes(-len(image) % 4)
        b.write(0, image)
        words = len(board) // 4
        b.write(RAM_SIZE - 4 - len(board), board + struct.pack("<I", (~words & 0xFFFF) << 16 | words))
        if b.read(0, len(image)) != image:
            raise PicoError("the chip's memory does not hold what was sent")
        self._run(ARM)
        self._until(lambda: b.reg(CLOCKS) & 0x80, "the fast clock")
        b.write(0x18002024, struct.pack("<I", 0xF0))    # the chip's notes to the computer
        b.set_reg(WATERMARK, 32)
        self._until(lambda: b.reg(STATUS, 4) & 0x20, "the firmware")
        b.set_reg(WAKE, b.reg(WAKE) | 2)
        b.set_reg(CLOCKS, 0x02)                         # keep the fast clock
        b.set_reg(SLEEP, b.reg(SLEEP) | 1)              # and stay awake
        b.set_reg(PULLS, 0)
        b.set_reg(INTERRUPT, b.reg(INTERRUPT, 2), 2)

    def _run(self, core: int) -> None:
        """Takes a core out of its reset"""
        for offset, value in ((0x408, 3), (0x800, 0), (0x408, 1)):
            self.bridge.write(core + offset, struct.pack("<I", value))
            self.bridge.word(core + offset)
            time.sleep(0.001)

    def _until(self, true, what: str, seconds: float = 2) -> None:
        end = time.monotonic() + seconds
        while not true():
            if time.monotonic() > end:
                raise PicoError(f"the Wi-Fi chip does not get ready ({what})")
            time.sleep(0.001)

    def load_channels(self, table: bytes) -> None:
        for at in range(0, len(table), 1024):
            part = table[at:at + 1024]
            flags = 1 << 12 | (2 if at == 0 else 0) | (4 if at + 1024 >= len(table) else 0)     # first, last
            data = b"clmload\0" + struct.pack("<HHII", flags, 2, len(part), 0) + part
            self.dcmd(driver.WLC_SET_VAR, data + bytes(-len(data) % 8), len(data), True)
        status = struct.unpack("<I", self.get("clmload_status", size=64)[:4])[0]
        if status:
            raise PicoError(f"the chip does not take the table of channels (status {status})")

    def dcmd(self, cmd: int, data: bytes, size: int, set_: bool) -> bytes:
        size = min(size, 1400)
        self.number = self.number + 1 & 0xFFFF
        data = data[:1400] if set_ else data + bytes(max(0, size - len(data)))
        body = struct.pack("<IIII", cmd, len(data), self.number << 16 | (2 if set_ else 0), 0) + data
        length = 12 + len(body)
        packet = struct.pack("<HHBBBBBBH", length, ~length & 0xFFFF, self.sent, 0, 0, 12, 0, 0, 0) + body
        self.sent = self.sent + 1 & 0xFF
        self.bridge.ask(SEND, len(packet), data=packet)
        end = time.monotonic() + 3
        while time.monotonic() < end:
            packet = self.bridge.ask(GET, 2000000)
            if len(packet) < 12:
                continue
            length, check, _, channel, _, begin = struct.unpack_from("<HHBBBB", packet)
            if length ^ check != 0xFFFF or channel & 15 or length < begin + 16 or length > len(packet):
                continue                # events and the like
            _, _, flags, status = struct.unpack_from("<IIIi", packet, begin)
            if flags >> 16 != self.number:
                continue
            if status or flags & 1:
                what = data.split(b"\0")[0].decode("ascii", "replace") if cmd in (driver.WLC_GET_VAR, driver.WLC_SET_VAR) else f"command {cmd}"
                raise driver.DriverError(f"the firmware refused to {'set' if set_ else 'get'} '{what}': error {status}")
            return packet[begin + 16:length]
        raise driver.DriverError("the firmware does not answer")


class Radio:
    """The Pico's chip under the measurement's control, as wifi.Radio is for a Pi's own. On the way out it is switched off."""

    def __init__(self, say=print, port: str | None = None):
        self.say, self.port, self.bridge = say, port, None

    def __enter__(self) -> "Radio":
        self.port = choose(self.port)
        self.bridge = Bridge(self.port)
        return self

    def load(self, image: bytes) -> Chip:
        """Starts the chip with this firmware, on channel 1. It never asks the chip to transmit: no scan, no network."""
        self.say("loading the receive firmware into the Pico's Wi-Fi chip")
        chip = Chip(self.bridge)
        chip.start(image, SETTINGS[0].read_bytes())
        version = chip.version()
        if "WLTEST" not in version or cyw43439.VERSION not in version:
            raise PicoError(f"the chip runs another firmware: {version}")
        chip.load_channels(CHANNELS[0].read_bytes())
        chip.command(driver.WLC_SET_PASSIVE_SCAN, 1)
        chip.set("mpc", 0)      # do not switch the radio off when idle
        said = []
        for country in ("XX", "US", ""):       # XX: the world
            try:
                if country:
                    chip.set_country(country)
                chip.command(driver.WLC_UP, 0)
                time.sleep(0.2)
                chip.tune(1)
                break
            except driver.DriverError as e:
                said.append(f"{country}: {e}")
        else:
            raise PicoError("no channel to start on. " + "; ".join(said))
        chip.set("phy_watchdog", 0)
        return chip

    def __exit__(self, *_exc) -> None:
        try:
            self.bridge.power(False)
        except (PicoError, OSError):        # after an error on the way there may be a request that is only half said
            self.bridge.close()
            self.bridge = Bridge(self.port)
            self.bridge.power(False)
        finally:
            self.bridge.close()
