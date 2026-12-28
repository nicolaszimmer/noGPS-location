# SPDX-License-Identifier: AGPL-3.0-or-later
"""Other frequencies on the BCM43455c0's 2.4 GHz channels.

The manufacturing firmware (7.120.5.1 C0 WLTEST) holds a table of 59 channels with 26 words each. The channel number
picks the row, the row's words go to the synthesizer. This module writes new rows for channels 2 to 11. The formulas below
give every one of the 59 original rows exactly (checked before each patch).

For long captures two instructions change as well: where the sample buffer starts, and how much it may hold. As it is, the
capture uses 16384 words of the chip's 49152. The MAC writes to words 6528 to 7195 now and then (measured by RPIThread's
author on the same chip), so the longer buffer starts above them."""

import hashlib
import struct
import urllib.request
from fractions import Fraction
from math import floor

SHA256 = "a8793f02aed5730fc8020e93e49911e6183458497e0b26be633a2e35d337ab8a"
SIZE = 507048
URL = ("https://raw.githubusercontent.com/seemoo-lab/nexmon/68720406f54ff16cad28fd3c51f2392aefad9fb7/"
       "firmwares/bcm43455/7_120_5_1_sta_C0/bcmdhd_mfg.bin_blob")
TABLE, ROWS, ROW = 0x54540, 59, struct.Struct("<26H")
XTAL_MHZ = Fraction(374, 10)
LOAD = 0x198000             # where the image lies in the chip's memory
LONG_US = 2000
LONG = (                    # address, original, new
    (0x1CF85E, "b3f5804f", "b3f5204f"),     # cmp r3, #0x4000 -> #0xa000: samples allowed
    (0x1CF8D2, "00f50042", "00f50052"),     # add r2, r0, #0x8000 -> #0x2000: the buffer's first word
)


class FirmwareError(Exception):
    pass


def verify(image: bytes) -> None:
    if len(image) != SIZE or hashlib.sha256(image).hexdigest() != SHA256:
        raise FirmwareError("this is not the firmware the scanner knows (BCM43455c0 7.120.5.1 WLTEST)")


def download() -> bytes:
    with urllib.request.urlopen(URL, timeout=60) as r:
        image = r.read(SIZE + 1)
    verify(image)
    return image


def rows(image: bytes) -> list[tuple[int, ...]]:
    return [ROW.unpack_from(image, TABLE + i * ROW.size) for i in range(ROWS)]


def nominal_mhz(channel: int) -> int:
    """What the firmware takes channel 1 to 13 for, whatever its row says."""
    return 2407 + 5 * channel


def sample_rate(channel: int, lo_mhz: float, other: bool = False) -> float:
    """As measured. Above the channel's nominal frequency: 20.02 MS/s (LTE cells at 2630 and 2680 MHz on a Pi 5: 20.020 and
    20.021, to about 0.001; pi5-wifi-sdr's test tones at 2600 to 3001 MHz, less exact). RPIThread's author measured the factor 961/960
    in the same chip's sample clock. Below it: less, by the ratio of the frequencies (its tones at 2220 and
    2300 MHz). other: the rate that does not fit these measurements, for a second try."""
    ratio = lo_mhz / nominal_mhz(channel)
    return 20e6 * ratio if (ratio < 1) != other else 20e6 * 961 / 960


def synth_words(mhz: int | Fraction) -> dict[int, int]:
    """The words of a row that follow from the frequency, by their place in it."""
    mhz = Fraction(mhz)
    vco = 3 * mhz if mhz < 4000 else 4 * mhz / 3
    cal, frac = floor(vco * 2**16 / XTAL_MHZ), floor(vco * 2**18 / XTAL_MHZ)
    out = {2: 2 * floor(vco * Fraction(2506, 10000)) + 1, 3: cal >> 16, 4: cal & 0xFFFF, 5: frac >> 16, 6: frac & 0xFFFF}
    for i, off in enumerate((10, 0, -10)):
        out[20 + i] = floor(2 * (mhz + off) / 5 + Fraction(1, 2))
        out[23 + i] = floor(2621440 / (mhz + off) + Fraction(1, 2))
    return out


def patch(image: bytes, tunings: dict[int, int | Fraction], long: bool = False) -> bytes:
    """The image with channel -> MHz as given; long: for captures of up to LONG_US. The loop filter and the 2.4 GHz front end's words come from the nearest
    original 2.4 GHz row (as in pi5-wifi-sdr's tuning measurements)."""
    verify(image)
    old = rows(image)
    for r in old:
        if any(r[i] != w for i, w in synth_words(r[1]).items()):
            raise FirmwareError(f"the table's row for {r[1]} MHz is not as expected")
    place = {r[0]: i for i, r in enumerate(old)}
    low_band = [r for r in old if r[0] <= 14]
    out = bytearray(image)
    for channel, mhz in tunings.items():
        if not 2 <= channel <= 11 or not 2220 <= mhz <= 3001:
            raise FirmwareError(f"channel {channel} at {mhz} MHz is out of range")
        row = list(min(low_band, key=lambda r: abs(r[1] - mhz)))
        row[0], row[1] = channel, round(mhz)
        for i, w in synth_words(mhz).items():
            row[i] = w
        ROW.pack_into(out, TABLE + place[channel] * ROW.size, *row)
    for address, original, new in LONG if long else ():
        at = address - LOAD
        if out[at:at + 4].hex() != original:
            raise FirmwareError(f"the code at {address:#x} is not as expected")
        out[at:at + 4] = bytes.fromhex(new)
    return bytes(out)
