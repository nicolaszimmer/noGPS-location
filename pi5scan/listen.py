# SPDX-License-Identifier: AGPL-3.0-or-later
"""A cell's own messages on the small chip (BCM43430A1): what the cell says about itself, not what its frequency suggests.

A record lasts 0.4 ms, and one alone is far too weak. But the chip begins to record at a chosen microsecond. So each cell is found once
more, its frames are counted on by the chip's clock, and records are taken only where the messages are: the MIB in subframe 0 of every
frame, SIB1 in subframe 5 of every second, in four versions that repeat every 80 ms. lte_stack (dsp/stack.c) then adds them all up.

Finding a cell takes the small computer half a minute at full load. That heats the crystal, and by then its frames are some 10 us from where
they were expected. So a short second search right before the listening tells where they are now, and the records overlap."""

import json
import struct
import subprocess
import time
from pathlib import Path

from . import bcm43430, operators, probe

FIND = 1584             # records to find a cell again: every 5 ms from 72 passes
AGAIN = 352             # right before the listening
# Subframe, and where in it a record begins, us. a, c and the MIB's hold the reference symbols 0 and 4 of one slot, b those of two slots, the
# other way round: that tells the carrier's offset. Together they hold the whole subframe.
PIECES = {"mib": (0, 470), "a": (5, -19), "b": (5, 190), "c": (5, 481), "d": (5, 690)}
EACH = 48               # records of each piece of SIB1 for each of the eight frames of 80 ms
MIB = 25                # and of the MIB
RECORDS = 8 * (4 * EACH + MIB)
FRAME = 10000


def parse(text: str) -> list[tuple[int, int]]:
    """'2650000:397,...' in kHz and PCI"""
    try:
        cells = [(int(khz), int(pci)) for khz, pci in (c.split(":") for c in text.split(","))]
    except ValueError:
        raise SystemExit(f"'{text}': write cells as kHz:PCI, separated by commas") from None
    if any(not 2_300_000 < khz < 2_700_000 or not 0 <= pci < 504 for khz, pci in cells) or len({oscillator(k) for k, _ in cells}) > 5:
        raise SystemExit(f"'{text}': up to five frequencies between 2300000 and 2700000 kHz, PCI 0 to 503")
    return cells


def oscillator(khz: int) -> int:
    """1 MHz beside the carrier, whose middle holds the MIB: the receiver is deaf on its own frequency."""
    return round(khz / 1000) + 1


def choose(now: float, start: float, length: float, counts: dict[tuple[int, str], int]) -> tuple[float, int, str]:
    """The next record: of all pieces that begin within a frame from now, one of those with the fewest records so far, for its share.
    start: when frame 0 began, length: of a frame, both by the chip's clock. Returns when to begin, the frame and the piece."""
    first, best = int((now - start) // length), None
    for frame in range(first, first + 3):
        for piece, (subframe, offset) in PIECES.items():
            at = start + frame * length + subframe * length / 10 + offset
            if not now <= at < now + length:
                continue
            key = (counts.get((frame % 8, piece), 0) / (MIB if piece == "mib" else EACH), at)
            if best is None or key < best[0]:
                best = key, at, frame, piece
    return best[1:]


def fold(tool: Path, *args) -> list[dict]:
    r = subprocess.run([str(tool), *map(str, args)], capture_output=True, text=True)
    if r.returncode:
        raise OSError(r.stderr.strip() or f"{tool.name} failed ({r.returncode})")
    return [json.loads(line) for line in r.stdout.splitlines()]


def measure(folder: Path, cells: list[tuple[int, int]], tool: Path, say, board: probe.Board = probe.ZERO) -> None:
    channels = list(bcm43430.CHANNELS)[-5:]
    tunings = dict(zip(channels, dict.fromkeys(oscillator(khz) for khz, _ in cells)))
    results = {"cells": []}
    with board.radio(say) as radio:
        chip = radio.load(board.chip.patch(board.firmware.read_bytes(), tunings))
        for khz, pci in cells:
            lo = oscillator(khz)
            chip.tune(next(c for c, mhz in tunings.items() if mhz == lo))
            time.sleep(0.1)
            chip.set("phy_deaf", 1)
            entry = {"khz": khz, "pci": pci, "lo_mhz": lo, "file": f"{khz}-{pci}.bin", "found": False}
            results["cells"].append(entry)
            find(chip, entry, folder, tool, FIND)
            if entry["found"]:
                first, length = entry["start"], FRAME * (1 + entry["slow_ppb"] * 1e-9)
                entry["again"] = find(chip, entry, folder, tool, AGAIN)     # if not, the first time has to do
                entry["moved_us"] = round((entry["start"] - first + length / 2) % length - length / 2, 1)
                listen(chip, entry, folder)
            say(f"{khz / 1000:.1f} MHz PCI {pci}: rhythm {entry['lte']:.1f}, " + (
                "found again, " + (f"its frames moved by {entry['moved_us']} us meanwhile" if entry["again"] else "but not a second time")
                + f", {RECORDS} records at its messages"
                if entry["found"] else "cell not found again"))
            (folder / "results.json").write_text(json.dumps(results, indent=1))


def find(chip, entry: dict, folder: Path, tool: Path, records: int) -> bool:
    """Where the cell's frames begin, by the chip's clock. If it is not found, what was recorded stays."""
    found = False
    path, times = folder / "find.bin", folder / "find.places"
    with open(path, "wb") as f:
        f.write(struct.pack("<8sIIdd", b"P5LTE2", probe.MEMORY, records, entry["lo_mhz"] * 1e6, probe.SPEED * 1e6))
        begun = probe.sweep(chip, f, records)
    times.write_bytes(struct.pack(f"<{records}I", *(b & 0xFFFFFFFF for b in begun)))
    rhythm = fold(tool, "--rate", probe.SPEED * 1e6, path, times)[0]
    entry.setdefault("lte", rhythm["lte"])
    if rhythm["lte"] >= probe.FOUND:
        for c in fold(tool, "--crystal", -rhythm["slow_ppb"], "--rate", rhythm["rate"], "--pci", entry["pci"], path, times, entry["khz"],
                      entry["khz"]):
            if c["pci"] == entry["pci"]:
                found = True
                entry.update(found=True, pss=c["pss"], sss=c["sss"], start=begun[0] + c["frame_us"], slow_ppb=rhythm["slow_ppb"],
                             rate=rhythm["rate"])
    if found:
        path.unlink()
        times.unlink()
    return found


def listen(chip, entry: dict, folder: Path) -> None:
    start, length = entry["start"], FRAME * (1 + entry["slow_ppb"] * 1e-9)
    counts: dict[tuple[int, str], int] = {}
    places = []
    with open(folder / entry["file"], "wb") as f:
        f.write(struct.pack("<8sIIdd", b"P5LTE2", probe.MEMORY, RECORDS, entry["lo_mhz"] * 1e6, probe.SPEED * 1e6))
        for k in range(RECORDS):
            if k % 200 == 0:        # the two clocks drift apart
                clock, host = probe.now(chip)
            at, frame, piece = choose(clock + (time.monotonic() - host) * 1e6 + chip.AHEAD, start, length, counts)
            f.write(chip.record(probe.MEMORY, probe.USUAL, begin=round(at) & 0xFFFFFFFF or 1))
            subframe = PIECES[piece][0]
            began = probe.times(chip)[0]
            places.append(((began - start - frame * length - subframe * length / 10 + 2 ** 31) % 2 ** 32 - 2 ** 31, frame, subframe))
            if abs(places[-1][0] - PIECES[piece][1]) < 20:
                counts[frame % 8, piece] = counts.get((frame % 8, piece), 0) + 1
    entry["missed"] = RECORDS - sum(counts.values())
    (folder / entry["file"]).with_suffix(".places").write_bytes(b"".join(struct.pack("<dii", *p) for p in places))


def recorded(folder: Path) -> bool:
    """Is this a recording of cells' messages, not a probe?"""
    results = folder / "results.json"
    return results.exists() and "cells" in json.loads(results.read_text())


def report(folder: Path, tool: Path, show: bool) -> None:
    """show: with area code and cell identity. Together they are as good as an address."""
    print((folder / "log.txt").read_text().strip())
    if not (folder / "results.json").exists():
        return
    for c in json.loads((folder / "results.json").read_text())["cells"]:
        print(f"\n{c['khz'] / 1000:.1f} MHz  PCI {c['pci']}", flush=True)
        if not c["found"]:
            print("  not found again")
            continue
        path = folder / c["file"]
        d, = fold(tool, "--crystal", -c["slow_ppb"], "--rate", c["rate"], path, path.with_suffix(".places"), c["khz"], c["pci"])
        print(f"  {d['records']} records on top of each other, {c['missed']} came too late; the cell's reference signals {d['crs_db']:+.0f} dB\n"
              f"  against everything else, its frames {d['late_us']:+.1f} us from where they were expected at first; the chip's clock\n"
              f"  drifted by {d['drift_us']:.1f} us meanwhile")
        fits = f"score {d['mib_score']:.0f}, 7 is needed"
        if "prb" not in d:
            print(f"  its MIB: not readable ({fits})")
            continue
        print(f"  its MIB: {d['prb'] * 0.2 if d['prb'] > 15 else {6: 1.4, 15: 3}[d['prb']]:g} MHz wide, sent from {d['ports']} antenna"
              f"{'s' * (d['ports'] > 1)} ({fits})")
        print(f"  its SIB1: {d['sib_records']} records, {d['sib_db']:+.0f} dB once added up, control messages {d['control']}, control size {d['control_size']:.2f}")
        if "plmn" not in d:
            # What phones get averages out: by 1 / the number of records of each of the eight frames. A real SIB1 leaves 0.2 and more.
            silent = d["sib_left"] < 0.04 + 20 / d["sib_records"] and d["sib_db"] > 6 and not d["control"]
            print("  no SIB1 in this recording: nothing repeats where it belongs" if silent
                  else "  its SIB1 could not be read")
            continue
        print(f"  its operator: {operators.name(d['plmn'])} ({', '.join(d['plmn'])}), band {d['sib_band']}"
              + (". It is barred: phones must not use it on their own" if d["barred"] else ""))
        print(f"  its area code {d['tac']}, its identity {d['cell_id']}: together as good as your address, do not publish them" if show else
              "  its area code and identity were read as well (--show shows them)")
