# SPDX-License-Identifier: AGPL-3.0-or-later
"""Measurements on the small chips (BCM43430A1: Zero W, 3B, some Zero 2 W; CYW43439: Pico W, on a computer's USB port). Does its oscillator lock at LTE frequencies, how fast does
it sample, how is the receiver balanced, and are there LTE cells in what it hears? A record is short and the chip less sensitive than
the Pi 5's: lte_fold adds up all records by their times. Only a cell's own sync signals count.

The Zeros have no cable, and the Wi-Fi is off meanwhile. So their measurement runs as a service of its own: it brings the
Wi-Fi back in any case, by a reboot if need be, and leaves its results in a folder."""

import array
import json
import math
import os
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from typing import Callable, NamedTuple

from . import bands, bcm43430, cyw43439, driver, pico, wifi

HOME = Path(__file__).resolve().parent.parent
FIRMWARE = HOME / "firmware/4343WA1-mfgtest.bin"
SERVICE = "pi5-lte-scan-probe"
USUAL = (2, 3)          # the test point that carries the received signal, 13 bits each for I and Q; every second sample, for longer records
MEMORY = 8192           # words of sample memory
CRYSTAL = 37.4          # MHz; its multiples are among the receiver's own tones
SPEED = CRYSTAL * 6 / 11    # MS/s: 20.4 on channels 7 to 11, by where those tones show up, by LTE itself, and by the chip's clock. 20.0 on channel 1.
PERIOD, STEP = 5000, 237    # us. A cell sends its two sync signals every 5 ms; together they take 138 us, a record 401 us.
PASSES = 95             # Records that begin 237 us later in the period each time cannot miss them: one in every pass has both.
RECORDS = PASSES * -(-PERIOD // STEP)
LOCKED = 101            # radio register, bit 0
FOUND = 4.5             # lte_fold's first question: LTE at all


class Board(NamedTuple):
    chip: object            # the module with its patch
    firmware: Path
    radio: Callable         # (say) -> what load()s a firmware and brings everything back in the end


ZERO = Board(bcm43430, FIRMWARE, lambda say: wifi.Radio(say, wifi.SMALL, alone=True))
PICO = Board(cyw43439, HOME / "firmware/43439A0-mfgtest.bin", pico.Radio)


def plan() -> dict[int, bands.Tuning]:
    """The whole of band 7, as on the Pi 5: channel -> tuning."""
    tunings = bands.plan(bands.BANDS[7])
    return dict(zip(list(bcm43430.CHANNELS)[-len(tunings):], tunings))


def times(chip) -> tuple[int, ...]:
    return chip.look(1, chip.TIMES, 2)


def now(chip) -> tuple[int, float]:
    """The same moment by the chip's clock, us, and by the computer's, s: a short recording's end. Its answer comes at once."""
    chip.record(1000, USUAL, 0, 1)
    host = time.monotonic()
    return times(chip)[1], host


def sweep(chip, f, records: int) -> list[int]:
    """The records, over and over through the 5 ms, and when each one began."""
    clock, host, begun = *now(chip), []
    for k in range(records):
        at = clock + int((time.monotonic() - host) * 1e6) + chip.AHEAD
        begin = at + (k * STEP % (PERIOD + STEP - 1) - at) % PERIOD
        f.write(chip.record(MEMORY, USUAL, begin=begin & 0xFFFFFFFF or 1))
        begun.append(times(chip)[0])
    return begun


def measure(folder: Path, say, board: Board = ZERO) -> None:
    """On the radio. Everything goes to files; nothing is judged here."""
    tunings, results = plan(), {"tunings": []}

    def save() -> None:
        (folder / "results.json").write_text(json.dumps(results, indent=1))

    def balance(chip) -> dict:
        """Mean and spread of a few records: how far off its middle the receiver is, and whether that holds still."""
        out = []
        for _ in range(8):
            words = array.array("I", chip.record(MEMORY, USUAL, 0, 2000))
            i, q = ([(w >> shift & 0x1FFF ^ 0x1000) - 0x1000 for w in words] for shift in (13, 0))
            mi, mq = sum(i) / len(i), sum(q) / len(q)
            out.append((round(mi), round(mq), round((sum((x - mi) ** 2 for x in i) / len(i) + sum((x - mq) ** 2 for x in q) / len(q)) ** 0.5)))
        return {"mean_i": [o[0] for o in out], "mean_q": [o[1] for o in out], "level": [o[2] for o in out]}

    def rate(chip, select2: int) -> float:
        """Words per microsecond, by the chip's own clock. Two lengths: what beginning and ending take falls out."""
        took = []
        for words in (MEMORY // 2, MEMORY):
            total = 0
            for _ in range(60):
                chip.record(words, (USUAL[0], select2), 0, 1)
                begin, end = times(chip)
                total += end - begin & 0xFFFFFFFF
            took.append(total / 60)
        return MEMORY / 2 / (took[1] - took[0]) if took[1] > took[0] else 0

    with board.radio(say) as radio:
        chip = radio.load(board.chip.patch(board.firmware.read_bytes(), {c: t.lo_mhz for c, t in tunings.items()}))
        say("firmware: " + chip.version().splitlines()[-1])
        results["normal"] = {"locked": chip.look(3, LOCKED, 1)[0] & 1, **balance(chip)}
        results["words_per_us"] = [rate(chip, k) for k in range(4)]
        save()
        if not results["words_per_us"][USUAL[1]]:       # a record that waits for its time would wait forever
            raise driver.DriverError("the chip's clock does not run")
        for channel, t in tunings.items():
            chip.tune(channel)
            time.sleep(0.1)
            entry = {**t._asdict(), "channel": channel, "radio": chip.look(3, 0, 192)}
            entry["locked"] = entry["radio"][LOCKED] & 1
            entry["listening"] = balance(chip)      # with the firmware's search for Wi-Fi frames and its automatic gain
            entry["words_per_us"] = rate(chip, USUAL[1])
            chip.set("phy_deaf", 1)
            entry["deaf"] = balance(chip)
            start, name = time.monotonic(), f"{t.lo_mhz}.bin"
            with open(folder / name, "wb") as f:
                f.write(struct.pack("<8sIIdd", b"P5LTE2", MEMORY, RECORDS, t.lo_mhz * 1e6, SPEED * 1e6))
                entry["begun"] = sweep(chip, f, RECORDS)
            entry["file"] = name
            results["tunings"].append(entry)
            save()
            say(f"{t.lo_mhz} MHz: {'locked' if entry['locked'] else 'NOT LOCKED'}, {RECORDS} records in {time.monotonic() - start:.0f} s")


def run(folder: Path, work) -> None:
    """The service: work(folder, say)."""
    log = (folder / "log.txt").open("w", buffering=1)
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(143))     # still brings the Wi-Fi back

    def say(text: str) -> None:
        print(f"{time.strftime('%H:%M:%S')} {text}", file=log)
    try:
        work(folder, say)
        say("done")
    except (wifi.WifiError, driver.DriverError, bcm43430.FirmwareError, OSError) as e:
        say(f"stopped: {e}")
    finally:
        for _ in range(90):
            if wifi.default_interfaces():
                break
            time.sleep(1)
        else:
            say("no network after 90 s: rebooting")
            log.flush()
            os.sync()
            subprocess.run(["systemctl", "reboot"])
        for p in (folder, *folder.iterdir()):
            os.chown(p, folder.parent.stat().st_uid, folder.parent.stat().st_gid)
        log.close()


def prepare(folder: Path, say, board: Board, needed: int | None = None) -> None:
    """The firmware, and room for the recordings (needed: bytes)"""
    if not board.firmware.exists():
        say(f"downloading {board.chip.URL}")
        board.firmware.parent.mkdir(exist_ok=True)
        board.firmware.write_bytes(board.chip.download())
    board.chip.verify(board.firmware.read_bytes())
    folder.mkdir(parents=True, exist_ok=True)
    needed = needed or len(plan()) * RECORDS * MEMORY * 4
    if shutil.disk_usage(folder).free < 1.1 * needed:
        raise wifi.WifiError(f"not enough space: {1.1 * needed / 1e6:.0f} MB needed")
    for old in folder.glob("*"):
        if old.name in ("index.json", "results.json", "log.txt") or old.suffix in (".bin", ".places"):
            old.unlink()


def on_pico(folder: Path, say, needed: int | None, work) -> None:
    """The Pico's radio is not the computer's: nothing is cut off, no service is needed. work(folder, say)"""
    prepare(folder, say, PICO, needed)
    pico.prepare(say)
    with (folder / "log.txt").open("w", buffering=1) as log:
        def note(text: str) -> None:
            line = f"{time.strftime('%H:%M:%S')} {text}"
            print(line, file=log)
            say(line)
        try:
            work(folder, note)
            note("done")
        except BaseException as e:
            print(f"stopped: {e}", file=log)
            raise


def start(folder: Path, say, needed: int | None = None, minutes: float = 4, *options: str) -> None:
    """needed: bytes of recordings; options: for the service"""
    wifi.need_root()
    found = wifi.problems(wifi.interface(), wifi.SMALL, alone=True)
    if found:
        raise wifi.WifiError("; ".join(found))
    prepare(folder, say, ZERO, needed)
    wifi.run("systemd-run", f"--unit={SERVICE}", "--collect", "--property=RuntimeMaxSec=1200", "--property=TimeoutStopSec=120",
             f"--property=ExecStopPost={HOME}/pi5-lte-scan restore", f"--setenv=PYTHONPATH={HOME}",
             sys.executable, "-B", "-m", "pi5scan", "probe", str(folder), "--service", *options)
    say(f"The measurement runs now, for about {minutes:.0f} minutes. The Wi-Fi goes off: this connection pauses or breaks.\n"
        f"If the Wi-Fi does not come back on its own, the Pi reboots. Afterwards: ./pi5-lte-scan probe {folder} --report")


def harmonics(t: dict) -> list[tuple[float, float]]:
    """The crystal's multiples in reach of a tuning: where each belongs and where a tone is seen, MHz from the oscillator."""
    out = []
    for n in range(math.ceil((t["lo_mhz"] - SPEED / 2) / CRYSTAL), math.floor((t["lo_mhz"] + SPEED / 2) / CRYSTAL) + 1):
        true = n * CRYSTAL - t["lo_mhz"]
        near = [khz / 1000 for khz, _ in t["strongest"] if abs(khz / 1000 / true - 1) < 0.03]
        if abs(true) > 3 and near:
            out.append((true, near[0]))
    return out


def report(folder: Path, tool: Path, say) -> None:
    """For reading and for sending: no place in it, and no more of a cell than its number."""
    print((folder / "log.txt").read_text().strip())
    if not (folder / "results.json").exists():
        return
    r = json.loads((folder / "results.json").read_text())
    print("\nsamples per microsecond of the chip's clock, for the four settings, on channel 1: " + "  ".join(f"{x:.2f}" for x in r["words_per_us"]))
    print("\n             oscillator   mean of I, of Q and level, each from the smallest to the largest of 8 records")
    span = lambda b: "  ".join(f"{min(b[k]):5}..{max(b[k]):<5}" for k in ("mean_i", "mean_q", "level"))     # noqa: E731
    print(f"2412 MHz     {'locked' if r['normal']['locked'] else 'NOT LOCKED':10}   {span(r['normal'])}")
    for t in r["tunings"]:
        print(f"{t['lo_mhz']} MHz     {'locked' if t['locked'] else 'NOT LOCKED':10}   {span(t['listening'])}\n{'fixed gain':>23}   {span(t['deaf'])}")
    with tempfile.TemporaryDirectory() as tmp:
        def fold(t: dict, *options, span: tuple = ()) -> list[dict]:
            times = Path(tmp) / "times.bin"
            times.write_bytes(struct.pack(f"<{len(t['begun'])}I", *(b & 0xFFFFFFFF for b in t["begun"])))
            out = subprocess.run([str(tool), *map(str, options), str(folder / t["file"]), str(times), *map(str, span)],
                                 capture_output=True, text=True)
            if out.returncode:
                raise OSError(out.stderr.strip() or f"lte_fold failed ({out.returncode})")
            return [json.loads(line) for line in out.stdout.splitlines()]

        def search(t: dict, way: tuple) -> list[dict]:
            say(f"searching {t['from_khz'] / 1000:.1f} - {t['to_khz'] / 1000:.1f} MHz" + (", spectrum the other way round" if way else ""))
            # The crystal drifts as the board warms up or cools down: 0.2 ppm from one tuning to the next, and over a recording 0.2 ppm are 7 us
            measured = [k for k, u in enumerate(r["tunings"]) if u["lte"] >= FOUND]
            slow = r["tunings"][min(measured, key=lambda k: abs(k - r["tunings"].index(t)))]["slow_ppb"] * (1 if way else -1)
            return fold(t, *way, "--crystal", slow, "--rate", best["rate"], span=(t["from_khz"], t["to_khz"]))

        print(f"\nis there any LTE in the recordings? Its 0.5 ms rhythm, all {RECORDS} records added up (above {FOUND}: yes; noise reaches 4)", flush=True)
        for t in r["tunings"]:
            t.update(fold(t, "--rate", SPEED * 1e6)[0])
            share = min(max(t["share"], 1e-4), 0.999)
            print(f"  {t['lo_mhz']} MHz  {t['lte']:5.1f}  " + (f"yes, {10 * math.log10(share / (1 - share)):+.0f} dB against everything else, clock "
                  f"{t['slow_ppb'] / 1000:+.2f} ppm, sample rate {t['rate'] / 1e6:.3f} MS/s" if t["lte"] >= FOUND else "no")
                  + f"   (by the chip's clock {t['words_per_us']:.2f} MS/s)", flush=True)
        print("\nmultiples of the crystal's 37.4 MHz among the chip's own tones, and the sample rate that puts them in their places:")
        for t in r["tunings"]:
            for true, seen in harmonics(t):
                print(f"  {t['lo_mhz'] + true:.2f} MHz  seen at {t['lo_mhz'] + seen:.2f}  {SPEED * true / seen:.2f} MS/s")
        print("\nthe chip's own tones, cut out before (MHz, in brackets dB above their surroundings), and what is left of the\n"
              "spectrum, dB, in 20 steps from the lowest frequency to the highest:")
        for t in r["tunings"]:
            tones = "  ".join(f"{t['lo_mhz'] + khz / 1000:.2f} ({db:.0f})" for khz, db in t["strongest"])
            print(f"  {t['lo_mhz']} MHz  {t['lines']} tones, {t['lines_share']:.0%} of the power: {tones or '-'}\n            "
                  + " ".join(f"{x:.0f}" for x in t["shape"]), flush=True)

        cells, best = [], max(r["tunings"], key=lambda t: t["lte"])
        if best["lte"] >= FOUND:
            print("\ncells (one counts if its second sync signal, above 4.5, tells its number; noise reaches 7.5 and 3.5):", flush=True)
            ways = {way: search(best, way) for way in ((), ("--not-mirrored",))}
            way = max(ways, key=lambda w: max(((c["pci"] >= 0, c["pss"]) for c in ways[w]), default=(False, 0)))
            for t in r["tunings"]:
                for c in ways[way] if t is best else search(t, way):
                    sure = c["pci"] >= 0
                    if sure or c["pss"] > 10:
                        print(f"  {c['khz'] / 1000:.1f} MHz  " + (f"PCI {c['pci']:3}" if sure else "not counted, number unreadable")
                              + f"  first sync signal {c['pss']:.0f}, second {c['sss']:.1f}", flush=True)
                    cells += [c] * sure
            print(f"spectrum {'not mirrored' if way else 'mirrored as on the Pi 5'}")
    print(f"\n{len(cells)} cell{'s' * (len(cells) != 1)} found")
