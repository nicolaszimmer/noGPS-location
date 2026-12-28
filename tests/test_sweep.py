# SPDX-License-Identifier: AGPL-3.0-or-later
"""How far a Pico's chip can be tuned (pi5scan/sweep.py): with a pretended chip that has two ends, a crystal that can be heard, and the bad habits of a real one. And the request for 1 MHz of a
record with the real firmware's machine code, if it is there with 'pip install unicorn'."""

import cmath
import json
import math
import random
import struct
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from pi5scan import cyw43439, driver, pico, sweep
from tests import test_bcm43430 as zero
from tests import test_cyw43439 as small
from tests.test_bcm43430 import IN, OUT, PI

class Chip:
    """As a real one: its bit always says that the oscillator has locked. Really it does so from 2310 to 2900 MHz, stays at the last frequency beyond, and above 3000 the firmware refuses.
    Below 2470 the sample rate is another one. And now and then the receiver is at its limit until it is tuned anew."""
    TIMES = cyw43439.TIMES

    def __init__(self, plan, never_well=()):
        self.plan, self.never_well, self.rng, self.us, self.span, self.tuned = plan, never_well, random.Random(1), 0.0, (0, 0), 0

    def tune(self, channel):
        self.wanted = self.plan.get(channel, 2412)
        if self.wanted > 3000:
            raise driver.DriverError("the firmware does not answer")
        self.at, self.deaf, self.tuned = min(max(self.wanted, 2310), 2900), False, self.tuned + 1
        self.rate, self.limit = 20.4 if self.at > 2470 else 19.1, self.tuned % 4 == 1 or self.wanted in self.never_well

    def set(self, name, value):
        assert (name, value) == ("phy_deaf", 1)
        self.deaf = True

    def look(self, what, first, count):
        if what == 1:
            return tuple(int(t) for t in self.span)
        assert (what, first, count) == (3, sweep.LOCKED, 1)
        return (0x41,)

    def record(self, words, select, first=0, count=None, begin=0):
        self.us += 1000 + self.rng.random()
        self.span = (self.us, self.us + 7 + words / self.rate)
        value = lambda: 4095 if self.limit else round(self.rng.gauss(0, 300)) & 0x1FFF          # noqa: E731
        return struct.pack(f"<{count}I", *(value() << 13 | value() for _ in range(count)))

    def get(self, name, request):
        _, begin, _, _, what, _, _, words, turn, _, _, _, less, *_, count, _, _ = driver.COLLECT.unpack(request)
        assert (name, what, self.deaf, count, self.limit) == ("sample_collect", sweep.NARROW, True, 205, False)
        mhz = self.at - ((turn + 2 ** 31) % 2 ** 32 - 2 ** 31) / 2 ** 32 * self.rate
        near, out = round(mhz / 37.4) * 37.4 * (1 + 3e-7) - mhz, []
        for n in range(sweep.VALUES):
            v = complex(self.rng.gauss(0, 60), self.rng.gauss(0, 60)) + (40 * cmath.exp(2j * math.pi * near * n * 20 / self.rate) if abs(near) < 0.5 else 0)
            v = v.conjugate() * 2540 / 2 ** less
            out += [max(-128, min(127, math.floor(v.real))), max(-128, min(127, math.floor(v.imag)))]
        return struct.pack(f"<I{len(out)}b", 1000, *out)


class Radio:
    """Several starts, each with ten frequencies"""
    starts, never_well = 0, ()

    def __init__(self, say, port):
        self.port = port

    def __enter__(self):
        return self

    def __exit__(self, *_):
        Radio.off = True

    def load(self, plan):
        Radio.starts += 1
        return Chip(plan, Radio.never_well)


class Sweep(unittest.TestCase):
    def go(self, first, last, never_well=()):
        Radio.starts, Radio.off, Radio.never_well, said = 0, False, never_well, []
        with tempfile.TemporaryDirectory() as tmp:
            keep = Path(tmp) / "all.json"
            (Path(tmp) / "43439A0-mfgtest.bin").write_bytes(b"")
            with mock.patch.object(pico, "Radio", Radio), mock.patch.object(pico, "FIRMWARE", Path(tmp)), mock.patch.object(cyw43439, "patch", lambda _, plan: plan), \
                    mock.patch.object(sweep.time, "sleep", lambda _: None):
                out = sweep.sweep("C", first, last, said.append, keep)
            self.assertEqual(json.loads(keep.read_text()), json.loads(json.dumps(out)))
        self.assertTrue(Radio.off)
        self.assertEqual(len(said), len(out))
        return out, said

    def test_frequencies(self):
        f = sweep.frequencies(2000, 3200)
        self.assertEqual((len(f), f == sorted(f), {round(abs(a - b), 3) for a, b in f} <= {4.675}), (64, True, True))
        self.assertEqual({sum(b == m for _, b in f) for _, m in f}, {2})                # each multiple from below and from above
        with self.assertRaises(driver.DriverError):
            self.go(2000, 2001)

    def test_both_ends_show(self):
        """Although the chip's own bit always says yes"""
        out, _ = self.go(2230, 2560)
        self.assertEqual({o["mhz"]: sweep.in_place(o) for o in out}, {o["mhz"]: o["mhz"] >= 2310 for o in out})
        self.assertEqual({o["mhz"] > 2470 for o in out if o["steady"]}, {True})
        self.assertGreater(max(o["tries"] for o in out if sweep.in_place(o)), 1)         # once it was at its limit
        text = "\n".join(sweep.report(out))
        self.assertRegex(text, r"in its place: 2314 to 2548 MHz, 14 times, 7 multiples from both sides, off by \d+\.\d kHz at most; 9 with a sample rate that was not steady\n")
        self.assertRegex(text, r"not there: 2239, 2249, 2277, 2286 MHz\n")
        self.assertIn("proves nothing", text)
        high, said = self.go(2840, 3030)
        self.assertRegex("\n".join(sweep.report(high)), r"in its place: 2847 to 2884 MHz, 3 times, 1 multiples from both sides, off by [01]\.\d kHz")
        self.assertEqual([o["mhz"] > 3000 for o in high], ["error" in o for o in high])
        self.assertIn("does not do it", said[-1])

    def test_at_its_limit_it_says_nothing(self):
        out, said = self.go(2530, 2630, never_well=(2585.275,))
        self.assertEqual([sweep.in_place(o) for o in out], [True, True, True, None, True, True])
        self.assertEqual(out[3]["tries"], sweep.TRIES)
        self.assertIn("at its limit, so this says nothing", said[3])
        text = "\n".join(sweep.report(out))
        self.assertIn("5 answers, 1 with the receiver at its limit, 0 refused", text)
        self.assertRegex(text, r"in its place: 2539 to 2623 MHz, 5 times, 2 multiples")

    def test_a_rate_a_little_beside_the_known_one(self):
        """A real chip had 20.28 million a second at this frequency. Taken for 20.4, the tone seemed to be 33 kHz beside its place"""
        chip = Chip({1: 2463.725})
        chip.tune(1), chip.tune(1)
        chip.rate = 20.28
        one = sweep.look(chip, 2463.725, 2468.4)
        self.assertEqual((one["steady"], sweep.in_place(one)), (False, True))
        chip.rate = 20.4 * 1.0034
        self.assertTrue(sweep.look(chip, 2463.725, 2468.4)["steady"])

    def test_from_one_side_only_can_be_chance(self):
        seen = lambda mhz, multiple, off: {"mhz": mhz, "multiple": multiple, "locked": True, "rate": 19.1, "steady": False, "off_khz": off, "db": 10.0, "tries": 3}       # noqa: E731
        text = sweep.report([seen(2014.925, 2019.6, 4.7), seen(2024.275, 2019.6, -282.2), seen(2351.525, 2356.2, 4.7), seen(2360.875, 2356.2, 4.7)])
        self.assertIn("from one side only, which can be chance: 2015 MHz", text)
        self.assertEqual([t.split(",")[0] for t in text if t.startswith("in its place")], ["in its place: 2352 to 2361 MHz"])

    def test_a_tone_beside_its_place_does_not_count(self):
        """Such as the hits above 3000 MHz in the first sweep of a real chip: 18 kHz off, on the wrong sides"""
        one = {"mhz": 3174.325, "multiple": 3179.0, "locked": True, "rate": 20.42, "steady": True, "off_khz": -18.0, "db": 13.0, "tries": 1}
        self.assertIs(sweep.in_place(one), False)
        self.assertTrue(sweep.in_place({**one, "off_khz": 1.6}))
        self.assertFalse(sweep.in_place({**one, "off_khz": 1.6, "db": 5.0}))
        self.assertTrue(sweep.in_place({**one, "steady": False}))

    @unittest.skipUnless(small.IMAGE.exists() and zero.uc, "needs the firmware and unicorn")
    def test_with_the_real_code(self):
        """A tone 4.7 MHz above the oscillator, and one below: each comes out where it is, and as strong as it is"""
        fw, rng = small.Firmware(cyw43439.patch(small.IMAGE.read_bytes(), {})), random.Random(1)

        class Real:
            def get(self, name, params):
                fw.cpu.mem_write(IN, params.ljust(48, b"\0"))
                assert not fw.call(small.HANDLER, PI, small.CAPTURE_GET, 0, IN, stack=(48, OUT, 1400), limit=200_000_000)
                return bytes(fw.cpu.mem_read(OUT, 1400))
        for beside, more in ((4.675, 0.02), (-4.675, -0.03)):
            x = [800 * cmath.exp(2j * math.pi * (beside + more) / 20.4 * k) + complex(rng.gauss(0, 60), rng.gauss(0, 60)) for k in range(8192)]
            fw.memory = [(round(v.real) & 0x1FFF) << 13 | -round(v.imag) & 0x1FFF for v in x]
            y, less = sweep.narrow(Real(), beside, 20.4, True, 14)
            self.assertEqual(sweep.narrow(Real(), beside, 20.4, False, less), (y, less))
            khz, db = sweep.strongest([abs(sum(v * sweep.TURNS[k * m % len(sweep.TURNS)] for m, v in enumerate(y))) ** 2 for k in sweep.BINS], 20.4)
            self.assertAlmostEqual(khz, 1000 * more, delta=3)
            self.assertGreater(db, 30)
            self.assertAlmostEqual(math.sqrt(sum(abs(v) ** 2 for v in y) / len(y)) / 20, 800, delta=80)


if __name__ == "__main__":
    unittest.main()
