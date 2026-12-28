# SPDX-License-Identifier: AGPL-3.0-or-later
"""The Pico W that searches on its own (pico/main.c): what goes into its flash, and asking it over USB."""

import contextlib
import json
import os
import select
import struct
import time

from . import cyw43439, operators, pico, probe

NAME = "pi5-lte-scan scan 3"
HEAD = struct.Struct("<8s3I12H")        # pico/scan.h
BAND_7 = range(2620700, 2689400, 100)   # kHz


def data(say) -> bytes:
    """The chip's patched firmware, the board's settings, the table of channels"""
    board = probe.PICO
    if not board.firmware.exists():
        say(f"downloading {board.chip.URL}")
        board.firmware.parent.mkdir(exist_ok=True)
        board.firmware.write_bytes(board.chip.download())
    pico.prepare(say)
    tunings = {channel: t.lo_mhz for channel, t in probe.plan().items()}
    parts = [cyw43439.patch(board.firmware.read_bytes(), tunings), pico.SETTINGS[0].read_bytes(), pico.CHANNELS[0].read_bytes()]
    return HEAD.pack(b"P5PICO1", *map(len, parts), *(tunings.get(c, 0) for c in range(12))) + b"".join(p + bytes(-len(p) % 4) for p in parts)


class Line:
    """Text both ways"""

    def __init__(self, port: str):
        self.fd, self.rest = pico.connect(port), b""

    def ask(self, command: str, seconds: float):
        """What it says, line by line, until it is done"""
        os.write(self.fd, command.encode() + b"\n")
        end = time.monotonic() + seconds
        while True:
            while b"\n" not in self.rest:
                if not select.select([self.fd], [], [], max(0, end - time.monotonic()))[0]:
                    raise pico.PicoError(f"the Pico does not answer to '{command.split()[0]}'")
                self.rest += os.read(self.fd, 4096)
            line, self.rest = self.rest.split(b"\n", 1)
            try:
                said = json.loads(line)
            except ValueError:
                continue
            if "error" in said:
                raise pico.PicoError(said["error"])
            yield said
            if "done" in said or list(said) == ["name"]:        # hello's answer; the log's settings have a name, too
                return

    def close(self) -> None:
        fd, self.fd = self.fd, None
        if fd is not None:
            os.close(fd)


@contextlib.contextmanager
def connected(say, begin: str = "starting the Pico's Wi-Fi chip as a receiver", port: str | None = None):
    line = Line(pico.choose(port))
    try:
        name = next(line.ask("hello", 20)).get("name")      # it may have to break off an observation of its own first
        if name != NAME:
            raise pico.PicoError(f"the Pico runs another program: {name}")
        if begin:
            say(begin)
        yield line
    finally:
        line.close()


def show(said: dict) -> None:
    if "missing" in said and "pci" in said:
        times = said["missing"]
        print(f"{said['khz'] / 1000:.1f} MHz  PCI {said['pci']:3}  not heard" + (f", {times} times in a row" if times > 1 else ""), flush=True)
    elif "pci" in said:
        print(f"{said['khz'] / 1000:.1f} MHz  PCI {said['pci']:3}  {said['snr_db']:+5.1f} dB against everything else in its middle 1 MHz"
              + ("; weak and heard for the first time: not confirmed yet" if said.get("unconfirmed") else ""), flush=True)
    elif "unclear" in said:
        print(f"{said['khz'] / 1000:.1f} MHz  something sends here, but its number is not clear", flush=True)


def who(cells: list[tuple[int, int]], raw: bool, show_all: bool, say, port: str | None = None) -> list[dict]:
    """The Pico reads the message of each cell itself (pico/ident.c)"""
    out = []
    with connected(say, port=port) as line:
        list(line.ask("on", 20))
        for khz, pci in cells:
            for said in line.ask(f"who {khz} {pci}", 600):
                if not show_all:        # where you are is nobody's business
                    said = {k: v for k, v in said.items() if k not in ("tac", "cell_id")}
                if raw:
                    print(json.dumps(said), flush=True)
                elif "message" in said:
                    what = said["message"]
                    if "plmn" in said:
                        what = (f"{operators.name([said['plmn']])} ({said['plmn']}), band {said['band']}, {1.4 if said['prb'] == 6 else said['prb'] / 5:g} MHz, "
                                f"{said['ports']} antenna{'s' * (said['ports'] > 1)}")
                    if "tac" in said:
                        what += f", area {said['tac']}, cell {said['cell_id']}"
                    print(f"{khz / 1000:.1f} MHz  PCI {said['pci']:3}  {what}; {sum(said['records'])} records, {said['ms'] / 1000:.0f} s", flush=True)
                if "message" in said:
                    out.append(said)
    return out


def scan(carriers: list[int], records: int, raw: bool, say, rates: bool = False, port: str | None = None) -> list[dict]:
    cells = []
    with connected(say, port=port) as line:
        list(line.ask("on", 20))
        if rates:
            for said in line.ask("rates", 60):
                print(json.dumps(said), flush=True)
            carriers = []
        else:
            carriers = carriers or list(BAND_7)
        for at in range(0, len(carriers), 8):
            part = carriers[at:at + 8]
            for said in line.ask(f"scan {records} {' '.join(map(str, part))}", 60 + len(part) * (60 + records / 10)):
                print(json.dumps(said), flush=True) if raw else show(said)
                if "pci" in said:
                    cells.append(said)
        list(line.ask("off", 3))
    if not raw and not rates:
        say(f"{len(cells)} cells found" if len(cells) != 1 else "1 cell found")
    return cells


def adaptive(carriers: list[int], count: int, every: float, discover: float, forget: bool, raw: bool, say, port: str | None = None) -> list[dict]:
    """Rounds that begin with what the Pico has heard before (pico/round.c). It remembers until it loses its power. Returns the last round's cells."""
    cells = {}
    with connected(say, port=port) as line:
        if forget:
            list(line.ask("forget", 3))
        for k in range(count):
            begun = time.monotonic()
            list(line.ask("on", 20))
            cells = {}
            for said in line.ask(f"round {round(1000 * discover)} {' '.join(map(str, carriers[:16]))}".strip(), 900):
                if raw:
                    print(json.dumps(said), flush=True)
                if "unconfirmed" in said:
                    cells[said["khz"], said["pci"]]["unconfirmed"] = True
                elif "pci" in said and "missing" not in said:
                    cells[said["khz"], said["pci"]] = said      # a cell may be found twice in a round
                elif "round" in said:
                    summary = said
                elif not raw:
                    show(said)
            list(line.ask("off", 3))
            if not raw:
                for cell in sorted(cells.values(), key=lambda c: (c["khz"], -c["snr_db"])):
                    show(cell)
                say(f"round {summary['round']}: {summary['found']} cells, {summary['new']} of them new, {summary['missing']} not heard. "
                    f"{summary['known_ms'] / 1000:.0f} s for what was known, {summary['discover_ms'] / 1000:.0f} s for the unknown, {summary['band']} % through the band"
                    + (". Most of what was known is missing: probably another place" if summary["moved"] else ""))
            if k < count - 1:
                time.sleep(max(0, begun + every - time.monotonic()))
    return list(cells.values())
