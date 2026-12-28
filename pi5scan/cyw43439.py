# SPDX-License-Identifier: AGPL-3.0-or-later
"""The CYW43439: Wi-Fi chip of the Pico W. A close relative of the BCM43430A1 (bcm43430.py): the same table of channels for the same crystal,
the same registers for recording. Differences:
- Much of the firmware is in the chip's ROM. The firmware in RAM replaces single ROM functions.
- An answer has to fit in one packet, some 1400 bytes. So the command's demand for 8 KB of room is lowered.
- Test tones are off on every channel, not only on foreign ones. All ways to one lead through two places in RAM: the calibration, which now
  only ever runs its receiving part (what the firmware itself does when it visits a channel briefly), and the player, which starts nothing."""

import hashlib
import struct
import urllib.request
from fractions import Fraction

from .bcm43430 import CHANNELS, ROW, FirmwareError, MHZ, PLL, branch, pll  # noqa: F401 (CHANNELS: for the measurements)

URL = ("https://raw.githubusercontent.com/Infineon/whd-expansion/0f13160971d02e7b1d4bd569da0d5eb96f2692d9/"
       "WHD/COMPONENT_WIFI5/resources/firmware/COMPONENT_43439/43439A0-mfgtest.bin")
SHA256 = "fc5ab38e57e7ce2dc3f7af04c4b76177955f9451d6e56eeedaa6ae75966be523"
SIZE = 237524
VERSION = "7.95.88"
TABLE, ROWS = 0x2D6DE, 14       # the table for the 37.4 MHz crystal

CAPTURE = 0x151D8               # in place of the firmware's own capture, which ends before 0x15534; firmware-src/build.sh 43439
CAPTURE_CODE = bytes.fromhex(
    "2de9f74f456c836bd5f82071044617f001070e46d3f810a0019202d0504661f0b5d97369002b00f0ba802046fef7e4fe0023a5f85235736940f2da61013b9bb2a5f85435"
    "204656f0abde81462046fdf743fe4ff4005340f2da611a46204656f07fde96f8232096f8223040f2d17143ea0233204643f23f0256f072de736833b14d49013bd5f88021"
    "9a1a8a42fad9b5f8923448f212029bb243f0320340f2d4712046a5f8923456f08dde082340f2dc711a46204656f054de40f2d67b40f2da785946002220460bf1010b56f0"
    "7bdec345f6d10023082240f2dc71204656f040dedff8d8b0d5f880314ff4fa61cbf80030012320461a4656f033de02234ff4fa611a46204656f02cde002302224ff4fa61"
    "204656f025de40f2611240f2e971204656f050de012340f2d5711a46204656f017deb5f85625b5f8543592b29bb29a4207d0d5f88031dbf800209b1af2899342efd3d5f8"
    "803101224ff4fa612046cbf80430002356f0fcdd002240f2e971204656f028de0023012240f2d571204656f0efddb5f892344a4623f032031b041b0c40f2da612046a5f8"
    "923456f013de31462046019a00f010f817b1504661f0e2d8002003b0bde8f08f9f86010098530100")
AUX = 0x15398
AUX_CODE = bytes.fromhex(
    "01000000010000002de9f843836b80461f6991f90c300d46042b164605d139462846bde8f84300f035b88c8cd1f81890b4f5aa7f2cbf4ff4aa64a4001444a64201d3bde8"
    "f88395f90c3063b938464fea890100f098fd384600f098fd46f8040b09f10109ebe7012b02d159f8030bf5e7022b04d14946404656f0b2ddeee7d8f844301ffa89f2a3f8"
    "d823b3f8da3398b2e4e70000838c2de9f04fb3f5aa7f28bf4ff4aa734ff00009144687b002eb830304932c4b80461b684ff0806a44f8043b4b460391cdf80890049a9442"
    "02d307b0bde8f08f00252e46ab462f461946503301930398059100f04efd039800f04efd1d4940f30c0340f34c3e4feada6011f900c001ebda620efb0cf092f908200599"
    "03fb12000efb02f203fb0c22d8f8183004319a44019b074416448b42bb443544d7d1029a98f81f1009eb05035a440a410b41152102f3070203f307034f434e43a7eb0b00"
    "63702270019b0290a6eb05090234b1e798530100045501007f7d756a5a47311900e7cfb9a6968b8381838b96a6b9cfe7001931475a6a757d7f7d756a5a473119")
TIMES = 0x15398                 # begin and end of the last recording, us
CALIBRATE, PLAY, START_TONE = 0x15BEC, 0x14CCC, 0x872334
CHANGES = (     # address, now, new
    (0x15BFC, bytes.fromhex("0d46"), bytes.fromhex("1025")),                        # calibrate(): what = 16 instead of what it is told
    (0x14D7E, branch(0x14D7E, START_TONE, True), bytes.fromhex("aff30080")),        # the player: no start
    (0x1A93E, struct.pack("<H", 8192), struct.pack("<H", 48)))                      # sample_collect: the least room for its answer


def verify(image: bytes) -> None:
    if len(image) != SIZE or hashlib.sha256(image).hexdigest() != SHA256:
        raise FirmwareError("the firmware file is not the known manufacturing firmware (wrong size or checksum)")


def download() -> bytes:
    with urllib.request.urlopen(URL, timeout=60) as r:
        image = r.read()
    verify(image)
    return image


def rows(image: bytes) -> list[tuple[int, ...]]:
    return [ROW.unpack_from(image, TABLE + i * ROW.size) for i in range(ROWS)]


def patch(image: bytes, tunings: dict[int, int | Fraction]) -> bytes:
    """The image with the new capture, without test tones, and channel -> MHz as given."""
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
    for at, now, new in CHANGES:
        if out[at:at + len(now)] != now:
            raise FirmwareError(f"the code at {at:#x} is not as expected")
        out[at:at + len(new)] = new
    out[CAPTURE:CAPTURE + len(CAPTURE_CODE)] = CAPTURE_CODE
    out[AUX:AUX + len(AUX_CODE)] = AUX_CODE
    return bytes(out)
