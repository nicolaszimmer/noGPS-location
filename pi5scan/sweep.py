# SPDX-License-Identifier: AGPL-3.0-or-later
"""How far can the Wi-Fi chip of a Pico W be tuned? Without laboratory equipment, and without sending.

The chip's own crystal can be heard faintly at each multiple of its 37.4 MHz. These are known to some millionths, so they are a ruler: tuned to 4.7 MHz below or above one, it has to show
up there. Seen from both sides it cannot be something that the receiver makes by itself, as that would not change sides. The chip also has a bit that says whether its oscillator has locked;
on a real one it never said no, not even where nothing was in its place, so it is only noted.

At times the receiver is at its limit after a change of frequency, and gives the same number all the time. Then it is tuned anew, up to four times; if that does not help, this frequency says
nothing. What the ruler does not tell is how weak a signal may be: for that one needs a source of known strength."""

import cmath
import json
import math
import statistics
import struct
import time
from pathlib import Path

from . import bcm43430, cyw43439, driver, pico
from .probe import CRYSTAL, LOCKED, SPEED, times

BESIDE = CRYSTAL / 8                    # MHz from the multiple
MEMORY, VALUES, NARROW = 8192, 408, 4   # samples of a record; values of 1 MHz in a packet; how to ask the chip's code for them (firmware-src/bcm43430.c)
RECORDS, TRIES = 24, 4
CLEAR = 7                               # dB above its surroundings: a tone. Of so many records added up, noise alone reaches some 3
NEAR_KHZ, ROUGHLY_KHZ = 4, 40           # so near has it to be, if the sample rate is the known one; else that is only measured, to some thousandths
SAME = 0.005                            # so near to the known rate it is the known one: measured, that one was up to 0.0034 beside; another one of a real chip 0.006
LIMIT = 4000                            # of 4095


def frequencies(first: float, last: float) -> list[tuple[float, float]]:
    """(frequency, the crystal's multiple beside it), MHz: each multiple from below and from above"""
    around = [(round(n * CRYSTAL + side * BESIDE, 3), round(n * CRYSTAL, 1)) for n in range(1, 200) for side in (-1, 1)]
    return [f for f in around if first <= f[0] <= last]


def narrow(chip, off_mhz: float, rate: float, fresh: bool, less: int) -> tuple[list[complex], int]:
    """1 MHz around off_mhz beside the oscillator, of a new record or of the last one. less: how many bits the chip cuts off, so that 8 are left; if they were the wrong ones, it is asked
    for the same record again. Returns how many are right, too."""
    turn, words = round(-off_mhz / rate * 2 ** 32) & 0xFFFFFFFF, MEMORY if fresh else 0           # the chip hears the spectrum mirrored
    for _ in range(8):
        request = driver.COLLECT.pack(0, 0, 2, driver.COLLECT.size, NARROW, 5000, 0, words, turn, 0, 0, 0, less, 0, 0, 2, 3, 1 + VALUES // 2, 0, 0)
        data = chip.get("sample_collect", request)[:4 + 2 * VALUES]
        if len(data) < 4 + 2 * VALUES:
            raise driver.DriverError("the capture's answer is too short")
        v = struct.unpack_from(f"<{2 * VALUES}b", data, 4)[2:]           # the first value is only half
        top = max(map(abs, v))
        more = 2 if top > 126 else 1 if top > 110 else -min(4, int(math.log2(100 / max(top, 1)))) if top < 45 else 0
        if not more or not 4 <= less + more <= 26:
            break
        less, words = less + more, 0
    return [complex(i, -q) * 2.0 ** less / 2540 for i, q in zip(v[0::2], v[1::2])], less


def speed(chip, each: int = 16) -> float:
    """Samples in a microsecond, by the chip's own clock. Two lengths: what beginning and ending take falls out"""
    took = [0, 0]
    for k in range(2 * each):
        chip.record(MEMORY >> (k & 1), (2, 3), 0, 1)
        begin, end = times(chip)
        took[k & 1] += end - begin & 0xFFFFFFFF
    if took[0] <= took[1]:
        raise driver.DriverError("the chip's clock does not run")
    return MEMORY / 2 * each / (took[0] - took[1])


TURNS = [cmath.exp(-2j * math.pi * k / (VALUES - 1)) for k in range(VALUES - 1)]
BINS = range(-120, 121)                 # some 2.5 kHz each


def strongest(sums: list[float], rate: float) -> tuple[float, float]:
    """Of an averaged spectrum: where its peak is, in kHz from the middle, and how many dB it is above the rest"""
    k = max(range(len(sums)), key=sums.__getitem__)
    return BINS[k] * rate / 20 / (VALUES - 1) * 1000, 10 * math.log10(sums[k] / statistics.median(sums))


def at_its_limit(chip) -> bool:
    words = struct.unpack("<320I", chip.record(MEMORY, (2, 3), 0, 320))
    return sum(any(abs((w >> shift & 0x1FFF ^ 0x1000) - 0x1000) >= LIMIT for shift in (13, 0)) for w in words) > 32


def look(chip, mhz: float, multiple: float) -> dict:
    """At the frequency that the chip has been tuned to"""
    out = {"mhz": mhz, "multiple": multiple, "locked": bool(chip.look(3, LOCKED, 1)[0] & 1)}
    chip.set("phy_deaf", 1)             # no search for Wi-Fi frames, and the gain does not follow
    if at_its_limit(chip):
        return {**out, "limit": True}
    rate = speed(chip, 8)
    out["rate"], out["steady"] = round(rate, 3), abs(rate / SPEED - 1) < SAME
    rate, sums, less = SPEED if out["steady"] else rate, [0.0] * len(BINS), 14
    for _ in range(RECORDS):
        y, less = narrow(chip, multiple - mhz, rate, True, less)
        for j, k in enumerate(BINS):
            sums[j] += abs(sum(v * TURNS[k * m % len(TURNS)] for m, v in enumerate(y))) ** 2
    khz, db = strongest(sums, rate)
    return {**out, "off_khz": round(khz, 1), "db": round(db, 1)}


def in_place(one: dict) -> bool | None:
    """Is the crystal's multiple where it belongs? None: the receiver was at its limit, or the chip refused"""
    if "off_khz" not in one:
        return None
    return one["db"] >= CLEAR and abs(one["off_khz"]) <= (NEAR_KHZ if one["steady"] else ROUGHLY_KHZ)


def sweep(port: str | None, first: float, last: float, say, keep: Path | None = None) -> list[dict]:
    """All of them, ten for each start of the chip: so many channels of its table can get another frequency"""
    todo, out, channels = frequencies(first, last), [], list(bcm43430.CHANNELS)
    if not todo:
        raise driver.DriverError("no frequency between these two")
    image = (pico.FIRMWARE / "43439A0-mfgtest.bin").read_bytes()
    with pico.Radio(lambda _: None, port) as radio:
        while todo:
            now, todo = todo[:len(channels)], todo[len(channels):]
            plan = dict(zip(channels, now))
            chip = radio.load(cyw43439.patch(image, {c: mhz for c, (mhz, _) in plan.items()}))
            for k, (channel, (mhz, multiple)) in enumerate(plan.items()):
                tries = []
                try:
                    while len(tries) < TRIES and not (tries and in_place(tries[-1])):
                        if tries:
                            chip.tune(1)
                        chip.tune(channel)
                        time.sleep(0.05)
                        tries.append(look(chip, mhz, multiple))
                except driver.DriverError as e:         # beyond its range the firmware may refuse, or not come back: then the others get a new start
                    tries.append({"mhz": mhz, "multiple": multiple, "error": str(e)})
                one = {**max(tries, key=lambda o: (in_place(o) is True, "off_khz" in o, o.get("db", 0))), "tries": len(tries)}
                out.append(one)
                say(line(one))
                if keep:
                    keep.write_text(json.dumps(out))
                if "error" in tries[-1]:
                    todo = now[k + 1:] + todo
                    break
    return out


def line(one: dict) -> str:
    text = f"{one['mhz']:8.2f} MHz, crystal at {one['multiple']:.1f}: "
    if "error" in one:
        return text + "the chip does not do it: " + one["error"]
    if "limit" in one:
        return text + "the receiver is at its limit, so this says nothing"
    seen = f"{one['off_khz']:+6.1f} kHz, {one['db']:.0f} dB; {one['rate']:.2f} MS/s{'' if one['steady'] else ', not steady'}; {'locked' if one['locked'] else 'NOT LOCKED'}"
    return text + ("in its place  " if in_place(one) else "not there     ") + seen + (f"; {one['tries']} tries" if one["tries"] > 1 else "")


def report(all_: list[dict]) -> list[str]:
    asked, text = [o for o in all_ if in_place(o) is not None], []
    text.append(f"{len(all_)} frequencies from {all_[0]['mhz']:.0f} to {all_[-1]['mhz']:.0f} MHz: {len(asked)} answers, {sum('limit' in o for o in all_)} with the receiver at its limit, "
                f"{sum('error' in o for o in all_)} refused")
    stretches = []
    for o in asked:
        if not in_place(o):
            stretches.append([])
        elif stretches and stretches[-1]:
            stretches[-1].append(o)
        else:
            stretches.append([o])
    both_sides = lambda s: len({o["multiple"] for o in s if o["mhz"] < o["multiple"]} & {o["multiple"] for o in s if o["mhz"] > o["multiple"]})     # noqa: E731
    alone, stretches = [o for s in stretches if not both_sides(s) for o in s], [s for s in stretches if both_sides(s)]
    for s in stretches:
        rough = sum(not o["steady"] for o in s)
        text.append(f"in its place: {s[0]['mhz']:.0f} to {s[-1]['mhz']:.0f} MHz, {len(s)} times, {both_sides(s)} multiples from both sides, off by {max(abs(o['off_khz']) for o in s):.1f} kHz at most"
                    + (f"; {rough} with a sample rate that was not steady" if rough else ""))
    if not stretches:
        text.append("in its place: nowhere")
    if alone:       # with only the measured rate, one look in seven finds something within 40 kHz by chance, and there are up to four
        text.append("from one side only, which can be chance: " + ", ".join(f"{o['mhz']:.0f}" for o in alone) + " MHz")
    text.append("not there: " + (", ".join(f"{o['mhz']:.0f}" for o in asked if not in_place(o)) or "nowhere") + " MHz")
    never = asked and all(o["locked"] for o in asked)
    text.append("the chip's own bit: " + ("always locked, so it proves nothing" if never else "not locked at " + ", ".join(f"{o['mhz']:.0f}" for o in asked if not o["locked"]) + " MHz"))
    return text


def run(port: str | None, first: float, last: float, keep: str | None) -> None:
    pico.prepare(print)
    path = pico.FIRMWARE / "43439A0-mfgtest.bin"
    if not path.exists():
        path.write_bytes(cyw43439.download())
    since = time.monotonic()
    say = lambda text: print(text, flush=True)          # noqa: E731
    out = sweep(port, first, last, say, Path(keep) if keep else None)
    print(f"\n{(time.monotonic() - since) / 60:.0f} minutes")
    print("\n".join(report(out)))
