# SPDX-License-Identifier: AGPL-3.0-or-later
"""The BCM43430A1: Wi-Fi chip of the Zero W, the 3B and some Zero 2 W ("BCM43430/1" in the kernel's log). 2.4 GHz only.

As on the Pi 5's chip there is a manufacturing firmware that records raw samples, and a table that turns the channel number
into radio register values. Differences:
- The table holds 14 rows of 33 words. Only three follow from the frequency: MHz, and 12 f / 37.4 MHz as 16.16 bits.
- The firmware answers with a whole recording at once, 2048 samples at most. New code (firmware-src/bcm43430.c) fills the whole sample
  memory of 8192 words, at a given time if wanted, and reads it piece by piece.
- Every change of channel ends with a calibration that plays test tones. On all channels but 1, which keeps its normal frequency, the
  new code runs only its receiving part and blocks all three places that can start a tone."""

import hashlib
import struct
import urllib.request
from fractions import Fraction
from math import floor

URL = ("https://raw.githubusercontent.com/Infineon/whd-expansion/0f13160971d02e7b1d4bd569da0d5eb96f2692d9/"
       "WHD/COMPONENT_WIFI5/resources/firmware/COMPONENT_4343W/4343WA1-mfgtest.bin")
SHA256 = "00b5e0c87571b7d259c6168fb8e37c312cd011a8465a071776bef35c2a0c3cb1"
SIZE = 397936
VERSION = "7.45.98.120"

ROW = struct.Struct("<33H")
TABLE, ROWS = 0x54856, 14       # the table for the 37.4 MHz crystal that all Pis with this chip have
MHZ, PLL = 17, 20               # columns
CHANNELS = range(2, 12)

CAPTURE = 0x32F44
CAPTURE_CODE = bytes.fromhex(
    "2de9f84fd0f8fc50836bd5f82071044617f001070e469046d3f810a002d0504600f0b9ff7369002b00f097802046f9f729f80023a5f852357369"
    "40f2da61013b9bb2a5f854352046f4f73dff81462046f7f7d6fa4ff4005340f2da611a462046f5f79dfe96f8232096f8223040f2d17143ea0233"
    "204643f23f02f5f790fe736833b13c49013bd5f880219a1a8a42fad9b5f8923412229bb243f0320340f2d4712046a5f89234f4f719ff082340f2"
    "dc711a462046f5f773fedff8bcb0d5f880314ff4fa61cbf80030012320461a46f5f766fe40f2611240f2e9712046f4f7fefe012340f2d5711a46"
    "2046f5f758feb5f85625b5f8543592b29bb29a4207d0d5f88031dbf800209b1af2899342efd3d5f8803101224ff4fa612046cbf804300023f5f7"
    "3dfe002240f2e9712046f4f7d6fe0023012240f2d5712046f5f730feb5f892344a4623f032031b041b0c40f2da612046a5f89234f4f7c1fe4246"
    "31462046f5f7d4f917b1504600f01bff0020bde8f88f00bf9f86010048840200")
AUX = 0x28448
AUX_CODE = bytes.fromhex(
    "01000000010000002de9f8438c8c0646b4f5006f28bf4ff400540f461546836b38bfa400d3f81080d1f818901444a54201d3bde8f88397f90c30"
    "63b940464fea89010bf047fd40460bf047fd45f8040b09f10109ebe7012b02d159f8030bf5e7022b4946304602d1fff7abfceee7fff781fcebe7"
    "90f80a31012b18bf10210bf0fdb810b490f80a41012c02d110bc00f004bc10bc704790f80a31012b01d1fff79bbc7047")
TIMES = 0x28448        # begin and end of the last recording, us
CALIBRATE, PHY_MOD, PHY_WRITE = 0x336C4, 0x28CE2, 0x27E20
GUARD_CALIBRATE, GUARD_MOD, GUARD_WRITE = 0x284bc, 0x284ca, 0x284de
CALLS = (       # address, called now, to be called, with return
    (0x33822, CALIBRATE, GUARD_CALIBRATE, False), (0x3385E, CALIBRATE, GUARD_CALIBRATE, False), (0x33DDA, CALIBRATE, GUARD_CALIBRATE, True),
    (0x2F7D0, PHY_MOD, GUARD_MOD, True), (0x32796, PHY_MOD, GUARD_MOD, True), (0x31F76, PHY_WRITE, GUARD_WRITE, True))
POINTER = (0x51CB0, CALIBRATE | 1, GUARD_CALIBRATE | 1)     # the calibration in the firmware's table of radio functions
UNUSED = ((0x2840A, "1dd0", "74d0"), (0x28410, "56d0", "71d0"), (0x28418, "2de0", "6de0"))   # commands in whose place the new code is


class FirmwareError(Exception):
    pass


def verify(image: bytes) -> None:
    if len(image) != SIZE or hashlib.sha256(image).hexdigest() != SHA256:
        raise FirmwareError("the firmware file is not the known manufacturing firmware (wrong size or checksum)")


def download() -> bytes:
    with urllib.request.urlopen(URL, timeout=60) as r:
        image = r.read()
    verify(image)
    return image


def pll(mhz: int | Fraction) -> tuple[int, int]:
    word = floor(Fraction(mhz) * 12 / Fraction(374, 10) * 2**16)
    return word >> 16, word & 0xFFFF


def rows(image: bytes) -> list[tuple[int, ...]]:
    return [ROW.unpack_from(image, TABLE + i * ROW.size) for i in range(ROWS)]


def branch(at: int, to: int, link: bool) -> bytes:
    """Thumb-2 BL or B.W."""
    off = to - (at + 4)
    s, i1, i2 = off >> 31 & 1, off >> 23 & 1, off >> 22 & 1
    return struct.pack("<HH", 0xF000 | s << 10 | off >> 12 & 0x3FF,
                       (0xD000 if link else 0x9000) | (~(i1 ^ s) & 1) << 13 | (~(i2 ^ s) & 1) << 11 | off >> 1 & 0x7FF)


def patch(image: bytes, tunings: dict[int, int | Fraction]) -> bytes:
    """The image with the new capture, the guards against test tones, and channel -> MHz as given."""
    verify(image)
    old, out = rows(image), bytearray(image)
    for channel, row in enumerate(old, 1):
        if row[0] != channel or row[1] != row[MHZ] or row[PLL:PLL + 2] != pll(row[1]):
            raise FirmwareError(f"the table's row for channel {channel} is not as expected")
    for channel, mhz in tunings.items():
        if channel not in CHANNELS:
            raise FirmwareError(f"channel {channel} cannot be changed")
        row = list(min(old, key=lambda r: abs(r[1] - mhz)))     # the analogue settings of the nearest original channel
        row[0], row[1], row[MHZ], row[PLL:PLL + 2] = channel, round(mhz), round(mhz), pll(mhz)
        ROW.pack_into(out, TABLE + (channel - 1) * ROW.size, *row)

    def replace(at, was, new):
        if out[at:at + len(was)] != was:
            raise FirmwareError(f"the code at {at:#x} is not as expected")
        out[at:at + len(new)] = new
    for at, now, to, link in CALLS:
        replace(at, branch(at, now, link), branch(at, to, link))
    at, was, new = POINTER
    replace(at, struct.pack("<I", was), struct.pack("<I", new))
    for at, was, new in UNUSED:         # to "unsupported"
        replace(at, bytes.fromhex(was), bytes.fromhex(new))
    replace(CAPTURE, b"", CAPTURE_CODE)
    replace(AUX, b"", AUX_CODE)
    return bytes(out)
