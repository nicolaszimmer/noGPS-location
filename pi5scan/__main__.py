# SPDX-License-Identifier: AGPL-3.0-or-later
"""pi5-lte-scan: LTE cells around you, received with a Raspberry Pi 5's own Wi-Fi chip."""

import argparse
import array
import json
import lzma
import os
import signal
import struct
import subprocess
import sys
import tempfile
import time
from fractions import Fraction
from pathlib import Path

from . import bands, bcm43430, driver, fwpatch, listen, locate, neighbours, operators, probe, wifi

HOME = Path(__file__).resolve().parent.parent
BUILD = HOME / "build"
FIRMWARE = HOME / "firmware/bcmdhd_mfg.bin_blob"
HEADER = struct.Struct("<8sIIdd")   # dsp/search.c
MIN_SAMPLES = 15000
SILENT = 12     # so many good recordings of SIB1's place without one, though every second should have it: the cell sent none meanwhile


def say(*text) -> None:
    print(*text, file=sys.stderr, flush=True)


def build(*programs: str) -> None:
    r = subprocess.run(["make", "-s", "-C", str(HOME), *(f"build/{p}" for p in programs)], capture_output=True, text=True)
    if r.returncode:
        raise SystemExit(f"could not build {', '.join(programs)} (sudo apt install build-essential):\n{r.stderr}")


def usable(snapshots: list[bytes]) -> list[int]:
    """Which ones a file gets: not the answers that came out far too short."""
    least = max(4 * MIN_SAMPLES, 0.9 * max(map(len, snapshots), default=0))
    return [i for i, s in enumerate(snapshots) if len(s) >= least]


def write_snapshots(path: Path, lo_mhz: float, rate: float, snapshots: list[bytes]) -> int:
    """All cut to the shortest. How many are in the file."""
    good = [snapshots[i] for i in usable(snapshots)]
    if not good:
        raise driver.DriverError("the chip gave no usable snapshots")
    n = min(len(s) for s in good) // 4
    with open(path, "wb") as f:
        f.write(HEADER.pack(b"P5LTE1", n, len(good), lo_mhz * 1e6, rate))
        for s in good:
            f.write(s[:4 * n])
    return len(good)


def level(snapshots: list[bytes]) -> tuple[float, float]:
    """RMS of I and Q without their mean, and the share of samples at the largest value seen (clipping)."""
    words = memoryview(b"".join(snapshots[:20])).cast("h")
    i, q = words[::2].tolist(), words[1::2].tolist()
    mi, mq = sum(i) / len(i), sum(q) / len(q)
    rms = (sum((x - mi) ** 2 for x in i) / len(i) + sum((x - mq) ** 2 for x in q) / len(q)) ** 0.5
    top = max(max(map(abs, i)), max(map(abs, q)))
    return rms, sum(abs(x) >= top - 1 for x in i + q) / (2 * len(i))


def search(path: Path, tuning: dict, count: int, *options: str) -> list[dict]:
    r = subprocess.run([str(BUILD / "lte_search"), "--from", str(tuning["from_khz"]), "--to", str(tuning["to_khz"]),
                        "--search", str(count), *options, str(path)], capture_output=True, text=True)
    if r.returncode:
        raise SystemExit(r.stderr)
    return [json.loads(line) for line in r.stdout.splitlines()]


def analyse(folder: Path, count: int) -> tuple[list[dict], bool]:
    """The cells in a folder of captures (scan.json and a file per tuning), and whether they took the other sample rate."""
    tunings = json.loads((folder / "scan.json").read_text())
    def rate(t, other=False):
        return ["--fs", str(fwpatch.sample_rate(t["channel"], t["lo_mhz"], other))]
    # The second and third: should this chip behave unlike the ones measured so far, say so.
    for what, other, options in (("", False, rate), ("with another sample rate", True, lambda t: rate(t, True)),
                                 ("with the spectrum not mirrored", False, lambda t: [*rate(t), "--not-mirrored"])):
        if what:
            say(f"no cell; trying again {what}")
        cells, ppb = [], None
        for t in tunings:
            say(f"searching {t['from_khz'] / 1000:.1f} - {t['to_khz'] / 1000:.1f} MHz (band {t['band']})")
            found = search(folder / t["file"], t, count, *options(t), *([] if ppb is None else ["--ppb", f"{ppb:.0f}"]))
            sure = [c for c in found if "prb" in c]
            if ppb is None and sure:
                best = max(sure, key=lambda c: c["snr_db"])
                ppb = best["offset_hz"] / best["khz"] * 1e6     # one crystal: every cell is off by the same share
            for c in found:
                c["band"], c["earfcn"] = t["band"], bands.earfcn(t["band"], c["khz"])
                if not any(o["khz"] == c["khz"] and o["pci"] == c["pci"] for o in cells):
                    cells.append(c)
        if cells:
            if what:
                say(f"NOTE: cells appear only {what}. Please report this: the chip behaves differently there.")
            return sorted(cells, key=lambda c: c["khz"]), other
    return [], False


def identify(folder: Path, cells: list[dict], other: bool, only: str = "") -> list[dict]:
    """Adds operator, area and cell identity where the long captures (cells.json; or one file of them) have them. The decoder's
    lines."""
    index, lines = folder / "cells.json", []
    for f in json.loads(index.read_text()) if index.exists() else []:
        here = {c["pci"]: c for c in cells if c["khz"] == f["khz"] and "phich" in c and "plmn" not in c}
        if not here or only not in ("", f["file"]):
            continue
        r = subprocess.run([str(BUILD / "lte_sib1"), "--fs", str(fwpatch.sample_rate(f["channel"], f["khz"] / 1000, other)),
                            str(folder / f["file"]), *(":".join(map(str, (
                                c["khz"], c["offset_hz"], c["pci"], c["duplex"].lower(), c["prb"], c["ports"], *c["phich"])))
                                for c in here.values())], capture_output=True, text=True)
        say(r.stderr.strip() or f"lte_sib1 failed ({r.returncode})")
        for line in r.stdout.splitlines():
            found = json.loads(line)
            if "plmn" not in found:
                here[found["pci"]]["no_sib1_in"] = here[found["pci"]].get("no_sib1_in", 0) + found["clear"]
                continue
            here[found["pci"]].pop("no_sib1_in", None)
            here[found["pci"]].update({k: found[k] for k in ("plmn", "tac", "cell_id", "barred")})
            if "messages" in found:
                here[found["pci"]]["system_info"] = {"window_ms": found["window_ms"], "messages": found["messages"]}
            lines.append(found | {"cell": ":".join(map(str, (
                found["khz"], found.get("true_offset_hz", 0), found["pci"], *(here[found["pci"]][k] for k in ("duplex", "prb", "ports")),
                *here[found["pci"]]["phich"]))).replace("FDD", "fdd").replace("TDD", "tdd")})
    return lines


def read_message(folder: Path, name: str, args: list[str], cells: list[dict]) -> dict:
    """The decoder's answer about recordings of one message; what it says of neighbours goes to its cell."""
    at = args.index("--window") + 2
    r = subprocess.run([str(BUILD / "lte_sib1"), *args[:at], str(folder / name), *args[at:]], capture_output=True, text=True)
    say(r.stderr.strip() or f"lte_sib1 failed ({r.returncode})")
    said = json.loads(r.stdout) if r.returncode == 0 else {"control": [], "whole": [], "late_ms": []}
    for c in cells:
        if "sibs" in said and (c["khz"], c["pci"]) == (said["khz"], said["pci"]):
            to = c.setdefault("neighbours", {"same_carrier": [], "carriers": []})
            to["same_carrier"] += [p for p in said["own"] if p not in to["same_carrier"]]
            for f in said["carriers"]:
                band, khz = bands.carrier(f["earfcn"]) or (None, None)
                to["carriers"].append({"khz": khz, "band": band, "earfcn": f["earfcn"], "priority": f["priority"] if f["priority"] >= 0 else None,
                                       "measure_prb": f["prb"], "cells": f["cells"]})
    return said


def capture_neighbours(chip, channel: int, folder: Path, found: list[dict], requested: list[float], cells: list[dict], other: bool, seconds: float) -> None:
    """What the cells just read say of others: recordings aimed at those messages, on the channel that is still tuned. Into
    neighbours.json and a file per message."""
    messages = neighbours.wanted([c for c in found if "messages" in c], requested)
    for c in found:
        if neighbours.WANTED & {sib for m in c.get("messages", []) for sib in m["sibs"]} and not any(m.cell is c for m in messages):
            say(f"{c['khz'] / 1000:.1f} MHz, PCI {c['pci']}: names neighbours, but the count of its frames was not heard")
    index = folder / "neighbours.json"

    def decode(m: neighbours.Message) -> dict:
        khz, keep = m.cell["khz"], usable(m.snapshots)
        name = f"cell-{khz}kHz-{m.cell['pci']}-message-{m.number + 1}.bin"
        rate = fwpatch.sample_rate(channel, khz / 1000, other)
        write_snapshots(folder / name, khz / 1000, rate, m.snapshots)
        args = ["--fs", f"{rate * m.cell['rate']:.3f}", "--window", f"{m.first % 10}:{m.window}", m.cell["cell"], *(str(m.started[i]) for i in keep)]
        entries = {e["file"]: e for e in (json.loads(index.read_text()) if index.exists() else [])}
        entries[name] = {"file": name, "args": args}
        index.write_text(json.dumps(list(entries.values()), indent=1))
        said = read_message(folder, name, args, cells)
        by_place = dict(zip(keep, said["late_ms"]))
        said["late_ms"] = [by_place.get(i) for i in range(len(m.snapshots))]
        late = [x for x in said["late_ms"][m.checked:] if x is not None]
        if late:
            say(f"  the last {len(late)} recordings began {min(late):+.2f} to {max(late):+.2f} ms from where they were aimed")
        return said

    for m in messages:
        say(f"{m.cell['khz'] / 1000:.1f} MHz, PCI {m.cell['pci']}: SIB {', '.join(map(str, m.sibs))} every {m.period / 100:g} s, "
            f"in {len(m.all)} places of {m.window} ms; frames known to {m.clock.spread * 1e3:.2f} ms")
    if messages:
        neighbours.record(lambda: chip.snapshot(channel, fwpatch.LONG_US), chip.awake, messages, decode, time.monotonic() + seconds)


def show(cells: list[dict], args) -> None:
    hide = args.at is not None      # the result is for others: no area and cell identity
    if args.json:
        for c in cells:
            print(json.dumps({k: v for k, v in c.items() if not hide or k not in ("tac", "cell_id")}))
        return
    if not cells:
        print("no LTE cell found")
        return
    width = {6: "1.4", 15: "3", 25: "5", 50: "10", 75: "15", 100: "20"}
    print(f"{'MHz':>7} {'band':>4} {'EARFCN':>6} {'PCI':>4} {'type':<4} {'width':<7} {'ports':<5} {'signal':>6} {'SNR':>5} {'seen':>4}  "
          f"{'operator':<12} {'area':>5} {'cell':>10}")
    for c in cells:
        mib = "prb" in c
        print(f"{c['khz'] / 1000:7.1f} {c['band']:4} {c['earfcn']:6} {c['pci']:4} {c['duplex']:<4} "
              f"{width[c['prb']] + ' MHz' if mib else '-':<7} {c['ports'] if mib else '-':<5} "
              f"{c['signal_db']:6.1f} {c['snr_db']:5.1f} {c['seen'] + c['weak']:4}  "
              + (f"{operators.name(c['plmn']):<12} " + (f"{'(hidden)':>16}" if hide else f"{c['tac']:5} {c['cell_id'] >> 8:>7}/{c['cell_id'] & 255}")
                 if "plmn" in c else "no SIB1" if c.get("no_sib1_in", 0) >= SILENT else "-"))
    print("signal: dB, relative to this chip's input; SNR: of the sync signal; seen: in how many snapshots")
    if any(c.get("no_sib1_in", 0) >= SILENT for c in cells):
        print("no SIB1: heard well, but meanwhile the cell did not send the message that has the operator. One cell was seen to do so only at times")
    if any("plmn" in c for c in cells) and not hide:
        print("area: tracking area code; cell: base station/cell. Together they tell where you are: do not publish them")
    if any("neighbours" in c for c in cells) or getattr(args, "neighbours", 0):
        show_neighbours(cells)
    elif any(5 in blocks(c) for c in cells):
        print("some of these cells also list the operator's other carriers: 'scan --neighbours' reads that")


def blocks(cell: dict) -> set[int]:
    return {sib for m in cell.get("system_info", {}).get("messages", []) for sib in m["sibs"]}


def show_neighbours(cells: list[dict]) -> None:
    print("\nother carriers of the same operator, named by the cells themselves (SIB5):")
    for c in cells:
        if "system_info" not in c:
            continue
        said = c.get("neighbours", {"same_carrier": [], "carriers": []})
        text = []
        for f in sorted(said["carriers"], key=lambda f: (-(f["priority"] if f["priority"] is not None else -1), f["earfcn"])):
            where = f"{f['khz'] / 1000:.1f} MHz (band {f['band']}" if f["khz"] else f"EARFCN {f['earfcn']} (unknown band"
            text.append(where + (f", priority {f['priority']}" if f["priority"] is not None else "") + ")"
                        + (f" with PCI {', '.join(map(str, f['cells']))}" if f["cells"] else ""))
        if said["same_carrier"]:
            text.append(f"on its own carrier PCI {', '.join(map(str, said['same_carrier']))}")
        print(f"{c['khz'] / 1000:7.1f} MHz, PCI {c['pci']:3}: " + ("; ".join(text) or ("not read" if 5 in blocks(c) else "sends no such list")))
    print("priority: 7 is what phones shall prefer")


def show_position(cells: list[dict], args) -> None:
    """--locate: where this is. --at: only how far that is from the true place, which can be shown to others."""
    fix, unknown = locate.locate(cells)
    if unknown:
        say(f"base stations not in the files: {len(unknown)}")
    if not fix:
        say("no position: " + ("no base station heard is known" if unknown else "no cell sent its identity"))
        return
    result = {"stations": len(fix.stations), "radius_m": fix.radius}
    if args.at:
        result["error_m"] = round(locate.distance(fix.lat, fix.lon, *args.at))
    else:
        result.update(lat=round(fix.lat, 4), lon=round(fix.lon, 4))
    if args.json:
        print(json.dumps({"position": result}))
        return
    of = f"from {len(fix.stations)} base station{'s' * (len(fix.stations) > 1)}"
    if args.at:
        print(f"position: {result['error_m']} m off (68 % radius: {fix.radius} m), {of}")
    else:
        print(f"position: {fix.lat:.4f}, {fix.lon:.4f} (68 % radius: {fix.radius} m), {of}\n"
              f"map: https://www.openstreetmap.org/?mlat={fix.lat:.4f}&mlon={fix.lon:.4f}#map=14/{fix.lat:.4f}/{fix.lon:.4f}")


def place(text: str) -> tuple[float, float]:
    try:
        lat, lon = map(float, text.split(","))
        if abs(lat) <= 90 and abs(lon) <= 180:
            return lat, lon
    except ValueError:
        pass
    raise argparse.ArgumentTypeError("latitude,longitude in degrees, such as 48.2082,16.3738")


def chosen_bands(text: str) -> list[bands.Band]:
    out = []
    for word in text.split(","):
        if not word.strip().isdigit() or int(word) not in bands.BANDS:
            raise SystemExit(f"unknown band '{word}'; possible: {', '.join(map(str, bands.REACHABLE))}")
        b = bands.BANDS[int(word)]
        if b.number not in bands.REACHABLE:
            raise SystemExit(f"band {b.number} ({b.low}-{b.high} MHz) is out of the Pi's reach: its chip tunes from about "
                             f"{bands.LOWEST_MHZ} to {bands.HIGHEST_MHZ} MHz. Possible: {', '.join(map(str, bands.REACHABLE))}")
        out.append(b)
    return out


def capture(chip, channel: int, count: int, us: int, requested: list[float] | None = None) -> list[bytes]:
    """requested: gets the time.monotonic() of every snapshot's request."""
    chip.tune(channel)
    time.sleep(0.1)
    snaps, failed = [], 0
    while len(snaps) < count:
        try:
            at = time.monotonic()
            snaps.append(chip.snapshot(channel, us))
            if requested is not None:
                requested.append(at)
        except driver.DriverError as e:
            failed += 1
            if failed > 5:
                raise driver.DriverError(f"captures keep failing: {e}") from None
    return snaps


def capture_cells(radio, image: bytes, folder: Path, cells: list[dict], count: int, other: bool, seconds: float = 0) -> None:
    """Long captures tuned to the cells found: into cells.json and a file per frequency. seconds: so long at most, per frequency,
    also what they say of their neighbours. What stays unreadable gets a second
    try on another channel: on one Pi a frequency was missing in the recording, though the search had just seen its cell."""
    index, used = [], {}
    for attempt in (1, 2):
        todo = sorted({c["khz"] for c in cells if "phich" in c and "plmn" not in c}, reverse=True)
        per_load = len(bands.CHANNELS) - 1
        for at in range(0, len(todo), per_load):
            free, channels = sorted(bands.CHANNELS, reverse=True), {}
            for khz in todo[at:at + per_load]:
                channel = next(c for c in free if c != used.get(khz))
                free.remove(channel)
                channels[channel], used[khz] = khz, channel
            chip = radio.load(fwpatch.patch(image, {c: Fraction(khz, 1000) for c, khz in channels.items()}, long=True))
            for channel, khz in channels.items():
                start, name = time.monotonic(), f"cell-{khz}kHz{'-again' * (attempt - 1)}.bin"
                requested = []
                snaps = capture(chip, channel, count, fwpatch.LONG_US, requested)
                n = write_snapshots(folder / name, khz / 1000, fwpatch.sample_rate(channel, khz / 1000), snaps)
                rms, _ = level(snaps)
                say(f"{khz / 1000:.1f} MHz: {n} long snapshots in {time.monotonic() - start:.1f} s, channel {channel}, level {rms:.0f}")
                index.append({"khz": khz, "file": name, "channel": channel})
                (folder / "cells.json").write_text(json.dumps(index, indent=1))
                found = identify(folder, cells, other, name)
                if seconds:
                    capture_neighbours(chip, channel, folder, found, [requested[i] for i in usable(snaps)], cells, other, seconds)


def scan(args) -> None:
    todo = [t for b in chosen_bands(args.band) for t in bands.plan(b)]
    if not FIRMWARE.exists():
        raise SystemExit("the receive firmware is missing: run './pi5-lte-scan firmware' first")
    image = FIRMWARE.read_bytes()
    fwpatch.verify(image)
    build("lte_search", "lte_sib1")
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(143))     # these, like Ctrl-C, still restore the Wi-Fi
    signal.signal(signal.SIGHUP, lambda *_: sys.exit(129))
    keep = Path(args.keep) if args.keep else None
    with tempfile.TemporaryDirectory(prefix="pi5-lte-scan-") as tmp:
        folder = keep or Path(tmp)
        folder.mkdir(parents=True, exist_ok=True)
        for old in ("cells.json", "neighbours.json"):       # of an earlier scan
            (folder / old).unlink(missing_ok=True)
        index = []
        per_load = len(bands.CHANNELS)
        with wifi.Radio(say) as radio:
            for at in range(0, len(todo), per_load):    # the tunings one firmware image can hold
                part = todo[at:at + per_load]
                # The highest frequency on the highest channel: its sample rate stays nearest to the nominal one.
                channels = dict(zip(list(bands.CHANNELS)[-len(part):], sorted(part, key=lambda t: t.lo_mhz)))
                chip = radio.load(fwpatch.patch(image, {c: t.lo_mhz for c, t in channels.items()}))
                for channel, t in channels.items():
                    start = time.monotonic()
                    snaps = capture(chip, channel, args.snapshots, 800)
                    name = f"band{t.band}-{t.lo_mhz}MHz.bin"
                    n = write_snapshots(folder / name, t.lo_mhz, fwpatch.sample_rate(channel, t.lo_mhz), snaps)
                    rms, clipped = level(snaps)
                    say(f"{t.lo_mhz} MHz: {n} snapshots in {time.monotonic() - start:.1f} s, level {rms:.0f}"
                        + (", OVERLOADED (move the Pi or its antenna)" if clipped > 0.02 else ""))
                    index.append({**t._asdict(), "file": name, "channel": channel, "level": round(rms, 1)})
            (folder / "scan.json").write_text(json.dumps(index, indent=1))
            if not args.no_names:
                cells, other = analyse(folder, args.search)
                try:
                    capture_cells(radio, image, folder, cells, args.long_snapshots, other, args.neighbours)
                except (driver.DriverError, wifi.WifiError) as e:   # the cells found are worth showing all the same
                    say(f"no operator names: {e}")
        if args.no_names:
            cells, other = analyse(folder, args.search)
        if keep and os.environ.get("SUDO_UID"):
            for p in (keep, *keep.iterdir()):
                os.chown(p, int(os.environ["SUDO_UID"]), int(os.environ["SUDO_GID"]))
        show(cells, args)
        if args.locate or args.at:
            show_position(cells, args)


def analyse_kept(args) -> None:
    build("lte_search", "lte_sib1")
    cells, other = analyse(args.folder, args.search)
    identify(args.folder, cells, other)
    index = args.folder / "neighbours.json"
    for e in json.loads(index.read_text()) if index.exists() else []:
        read_message(args.folder, e["file"], e["args"], cells)
    show(cells, args)
    if args.locate or args.at:
        show_position(cells, args)


def inspect(args) -> None:
    """What the recordings themselves look like, cells or not. Shows nothing that tells the place."""
    build("lte_inspect")
    files = [(t["file"], t["lo_mhz"], t["channel"]) for t in json.loads((args.folder / "scan.json").read_text())]
    if (args.folder / "cells.json").exists():
        files += [(f["file"], f["khz"] / 1000, f["channel"]) for f in json.loads((args.folder / "cells.json").read_text())]
    print(f"{'MHz':>7} {'channel':>7} {'length':>7} {'level':>5} {'weakest':>7} {'strongest':>9}  {'LTE':<9} spectrum, dB, -10 to +10 MHz")
    for name, mhz, channel in files:
        r = subprocess.run([str(BUILD / "lte_inspect"), "--fs", str(fwpatch.sample_rate(channel, mhz)), str(args.folder / name)],
                           capture_output=True, text=True)
        if r.returncode:
            raise SystemExit(r.stderr.strip())
        d = json.loads(r.stdout)
        print(f"{mhz:7.1f} {channel:7} {d['us'] / 1000:4.1f} ms {d['level']:5.0f} {d['low']:7.0f} {d['high']:9.0f}  "
              f"{('yes' if d['lte'] > 4 else 'no') + ' (' + format(d['lte'], '.0f') + ')':<9} " + " ".join(f"{b:5.1f}" for b in d["spectrum_db"]))
    print("LTE: does the recording hold any LTE signal, of whatever cell? In brackets how clearly; above 4 it is one")


def probe_small(args) -> None:
    folder, cells = args.folder.resolve(), listen.parse(args.cells) if args.cells else None
    if args.service:
        probe.run(folder, (lambda f, s: listen.measure(f, cells, BUILD / "lte_fold", s)) if cells else probe.measure)
    elif args.report:
        if listen.recorded(folder):
            build("lte_stack")
            listen.report(folder, BUILD / "lte_stack", args.show)
        else:
            build("lte_fold")
            probe.report(folder, BUILD / "lte_fold", say)
    elif args.pico:
        build("lte_fold")
        if cells:
            probe.on_pico(folder, say, 4 * probe.MEMORY * (len(cells) * listen.RECORDS + listen.FIND),
                          lambda f, s: listen.measure(f, cells, BUILD / "lte_fold", s, probe.PICO))
        else:
            probe.on_pico(folder, say, None, lambda f, s: probe.measure(f, s, probe.PICO))
        say(f"now: ./pi5-lte-scan probe {folder} --report")
    elif cells:
        build("lte_fold")       # the cells are found again on the spot
        size = 4 * probe.MEMORY * (len(cells) * listen.RECORDS + listen.FIND)
        probe.start(folder, say, size, 1 + 1.5 * len(cells), "--cells", args.cells)
    else:
        probe.start(folder, say)


def check(_args) -> None:
    ifname = wifi.interface()
    print(f"computer:  {wifi.model()}\nkernel:    {os.uname().release}\nWi-Fi:     {ifname or 'not found'}\nfirmware:  "
          f"{'present' if FIRMWARE.exists() else 'missing: ./pi5-lte-scan firmware'}")
    found = wifi.problems(ifname)
    print("\n".join("problem:   " + p for p in found) or "ready to scan (with sudo)")
    sys.exit(bool(found) or not FIRMWARE.exists())


def firmware(_args) -> None:
    if FIRMWARE.exists():
        fwpatch.verify(FIRMWARE.read_bytes())
        say("already here and intact")
        return
    say(f"downloading {fwpatch.URL}")
    image = fwpatch.download()
    FIRMWARE.parent.mkdir(exist_ok=True)
    FIRMWARE.write_bytes(image)
    say("downloaded; the checksum is right")


def selftest(_args) -> None:
    """Made-up signals through the search: does it work on this computer? No radio, no root."""
    build("lte_search", "lte_gen", "lte_sib1")
    want = {(2652800, 301, 100, 2), (2643200, 77, 50, 4)}
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "test.bin"
        subprocess.run([str(BUILD / "lte_gen"), str(path), "2648", str(fwpatch.sample_rate(11, 2648)), "16000", "100", "60", "4000",
                        "1", "2652800:301:100:2:fdd:150:512", "2643200:77:50:4:fdd:100:3"], check=True)
        start = time.monotonic()
        found = search(path, {"from_khz": 2640000, "to_khz": 2656000}, 40)
        took = time.monotonic() - start
        raw = lzma.decompress((HOME / "tests/data/fdd-20MHz-4ports.xz").read_bytes())
        write_snapshots(path, 2650, 20e6, [array.array("h", array.array("b", raw)).tobytes()])
        r = subprocess.run([str(BUILD / "lte_sib1"), str(path), "2650000:2000:397:fdd:100:4:2:0"], capture_output=True, text=True)
    named = '"plmn":["999-01"],"tac":101,"cell_id":19088641' in r.stdout
    got = {(c["khz"], c["pci"], c.get("prb"), c.get("ports")) for c in found}
    print(f"cell search:   {'OK' if got == want else f'FAILED: {got}'}; one tuning takes {took:.1f} s\n"
          f"operator code: {'OK' if named else f'FAILED: {r.stdout}{r.stderr}'}")
    sys.exit(got != want or not named)


def read_log(args) -> None:
    from . import logbook
    logbook.run(args, say)


def how_far(args) -> None:
    from . import sweep
    sweep.run(args.port, args.first, args.last, args.keep)


def on_its_own(args) -> None:
    from . import picoscan
    if args.data:
        args.data.write_bytes(picoscan.data(say))
    else:
        carriers = [round(1000 * m) for m in args.mhz]
        if args.who:
            picoscan.who([(khz, -1) for khz in carriers], args.json, args.show, say, args.port)
        elif args.adaptive:
            picoscan.adaptive(carriers, args.rounds, args.every, args.discover, args.forget, args.json, say, args.port)
        else:
            picoscan.scan(carriers, args.records, args.json, say, args.rates, args.port)


def main() -> None:
    p = argparse.ArgumentParser(prog="pi5-lte-scan", description=__doc__)
    sub = p.add_subparsers(dest="what", required=True)
    s = sub.add_parser("scan", help="scan LTE bands (root; the Wi-Fi is off meanwhile)")
    s.add_argument("--band", default="7", help=f"one or more of {','.join(map(str, bands.REACHABLE))} (default 7)")
    s.add_argument("--snapshots", type=int, default=150, help="per tuning (default 150)")
    s.add_argument("--no-names", action="store_true", help="only the cells, without operator, area and cell identity (faster)")
    s.add_argument("--long-snapshots", type=int, default=200, help="per cell frequency, for the operator (default 200)")
    s.add_argument("--neighbours", nargs="?", type=float, const=60, default=0, metavar="SECONDS",
                   help="also read which other carriers and cells the cells name (SIB4, SIB5); up to so long per frequency (default 60)")
    s.add_argument("--keep", metavar="FOLDER", help="keep the captures there, for 'analyse'")
    s.set_defaults(run=scan)
    a = sub.add_parser("analyse", help="search captures kept earlier; no radio, no root, on any computer")
    a.add_argument("folder", type=Path)
    a.set_defaults(run=analyse_kept)
    for x in (s, a):
        x.add_argument("--search", type=int, default=40, help="snapshots searched on every frequency; the rest where these show a sync signal (default 40)")
        x.add_argument("--json", action="store_true", help="one JSON line per cell")
        x.add_argument("--locate", action="store_true", help="estimate the position from the base stations heard; works offline")
        x.add_argument("--at", metavar="LAT,LON", type=place, help="the true position: shows only how far off the estimate is, and hides area and cell")
    i = sub.add_parser("inspect", help="what kept captures look like: level, spectrum, any LTE signal")
    i.add_argument("folder", type=Path)
    i.set_defaults(run=inspect)
    q = sub.add_parser("probe", help="Zero 2 W, Zero W, 3B (root), or a Pico W on USB: measurements with their Wi-Fi chip")
    q.add_argument("folder", type=Path)
    q.add_argument("--report", action="store_true", help="show the results; no root")
    q.add_argument("--cells", metavar="KHZ:PCI,...", help="listen to these cells' own messages instead: operator, area and identity")
    q.add_argument("--pico", action="store_true", help="with the Pico W on this computer's USB port; no root")
    q.add_argument("--show", action="store_true", help="with --report: show area code and cell identity as well")
    q.add_argument("--service", action="store_true", help=argparse.SUPPRESS)
    q.set_defaults(run=probe_small)
    g = sub.add_parser("log", help="a Pico W that observes on its own, without a computer: read its log, or --start it; no root")
    g.add_argument("mhz", nargs="*", type=float, help="with --start: carriers to begin with, in MHz, such as 2650; more are found on the way")
    g.add_argument("--start", nargs="?", type=int, const=300, metavar="SECONDS", help="observe every so many seconds (default 300) whenever nobody asks over USB")
    g.add_argument("--stop", action="store_true", help="observe no more")
    g.add_argument("--now", action="store_true", help="one observation now, into the log like the others")
    g.add_argument("--discover", type=float, default=5, metavar="SECONDS", help="with --start: time for unknown carriers in each observation (default 5)")
    g.add_argument("--full", type=int, default=60, metavar="MINUTES", help="with --start: while the cells with a known identity stay, only a short look at them, and all others "
                   "every so many minutes (default 60); 0: always all")
    g.add_argument("--name", help="with --start: a name for this Pico, for --json")
    g.add_argument("--json", action="store_true", help="all observations as one JSON object")
    g.add_argument("--upload", metavar="URL", help="send all observations to your own server (server/README.md)")
    g.add_argument("--wifi", metavar="URL", help="from now on the Pico uploads by itself over Wi-Fi to your own server; asks for the network and its password")
    g.add_argument("--wifi-every", type=int, default=60, metavar="MINUTES", help="with --wifi: how often (default 60); 0: only when asked with --send")
    g.add_argument("--country", default="DE", help="with --wifi: where you are, two letters (default DE): which channels may be used")
    g.add_argument("--wifi-off", action="store_true", help="no more; erases the network, its password and the key from the Pico")
    g.add_argument("--send", action="store_true", help="the Pico uploads by itself now")
    g.add_argument("--clear", action="store_true", help="erase the log on the Pico after reading it")
    g.add_argument("--port", help="with several Picos on USB: a part of its name in /dev/serial/by-id (on a Mac: /dev/cu.usbmodem...)")
    g.set_defaults(run=read_log)
    v = sub.add_parser("sweep", help="how far a Pico W's Wi-Fi chip can be tuned, and whether it hears anything there; it only listens; needs pico/'s lte_bridge on it; no root")
    v.add_argument("--from", dest="first", type=float, default=2000, metavar="MHZ", help="(default 2000)")
    v.add_argument("--to", dest="last", type=float, default=3200, metavar="MHZ", help="(default 3200)")
    v.add_argument("--port", help="with several Picos on USB: a part of its name in /dev/serial/by-id")
    v.add_argument("--keep", metavar="FILE", help="all numbers, as JSON")
    v.set_defaults(run=how_far)
    w = sub.add_parser("pico", help="which cells a Pico W with pico/'s lte_scan finds on its own; no root")
    w.add_argument("mhz", nargs="*", type=float, help="carriers to search; none: every 0.1 MHz of band 7, which takes long")
    w.add_argument("--records", type=int, default=640, help="of 0.4 ms for each carrier; more find weaker cells (default 640)")
    w.add_argument("--json", action="store_true", help="the Pico's own lines, with the times it took")
    w.add_argument("--adaptive", action="store_true", help="first the cells that the Pico has heard before, then a part of what is unknown")
    w.add_argument("--who", action="store_true", help="read each cell's own message, too: its operator; with --show also its area and identity")
    w.add_argument("--show", action="store_true", help="with --who: area and identity, which tell where you are")
    w.add_argument("--rounds", type=int, default=1, help="with --adaptive: so many times (default 1)")
    w.add_argument("--every", type=float, default=60, metavar="S", help="with --rounds: seconds from one round to the next (default 60)")
    w.add_argument("--discover", type=float, default=10, metavar="S", help="with --adaptive: seconds for the unknown in each round (default 10)")
    w.add_argument("--forget", action="store_true", help="with --adaptive: begin without what the Pico has heard before")
    w.add_argument("--rates", action="store_true", help="measure the sample rate on every channel instead: 20.4 million a second is needed")
    w.add_argument("--data", type=Path, metavar="FILE", help="for building lte_scan: write the chip's patched firmware and settings there")
    w.add_argument("--port", help="with several Picos on USB: a part of its name in /dev/serial/by-id")
    w.set_defaults(run=on_its_own)
    sub.add_parser("check", help="is this Pi ready? changes nothing").set_defaults(run=check)
    sub.add_parser("firmware", help="download the receive firmware").set_defaults(run=firmware)
    sub.add_parser("selftest", help="test the search with made-up signals").set_defaults(run=selftest)
    sub.add_parser("restore", help="bring the normal Wi-Fi back after a crash (root)").set_defaults(run=lambda _: wifi.restore(say))
    args = p.parse_args()
    try:
        args.run(args)
    except (wifi.WifiError, driver.DriverError, fwpatch.FirmwareError, bcm43430.FirmwareError, locate.LocateError, OSError) as e:
        raise SystemExit(f"pi5-lte-scan: {e}") from None
    except KeyboardInterrupt:
        raise SystemExit("stopped") from None


if __name__ == "__main__":
    main()
