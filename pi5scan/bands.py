# SPDX-License-Identifier: AGPL-3.0-or-later
"""LTE downlink bands and the plan of tunings that covers them."""

from typing import NamedTuple

# Tuned and locked in pi5-wifi-sdr's measurements, at spots from 2220 to 3001 MHz; at 2200 the synthesizer was at its end.
LOWEST_MHZ, HIGHEST_MHZ = 2220, 3001
HALF_SPAN_KHZ = 8000    # carriers this far from the tuned frequency are searched (the channel filter passes about 9 MHz)
# Wi-Fi channels every country allows; each carries one tuning. Channel 1 stays as it is: see wifi.Radio.
CHANNELS = range(2, 12)


class Band(NamedTuple):
    number: int
    low: int        # downlink, MHz
    high: int
    duplex: str
    earfcn: int     # of the low edge


BANDS = {b.number: b for b in (
    Band(1, 2110, 2170, "FDD", 0), Band(2, 1930, 1990, "FDD", 600), Band(3, 1805, 1880, "FDD", 1200),
    Band(4, 2110, 2155, "FDD", 1950), Band(5, 869, 894, "FDD", 2400), Band(7, 2620, 2690, "FDD", 2750),
    Band(8, 925, 960, "FDD", 3450), Band(12, 729, 746, "FDD", 5010), Band(13, 746, 756, "FDD", 5180),
    Band(20, 791, 821, "FDD", 6150), Band(25, 1930, 1995, "FDD", 8040), Band(28, 758, 803, "FDD", 9210),
    Band(30, 2350, 2360, "FDD", 9770), Band(38, 2570, 2620, "TDD", 37750), Band(40, 2300, 2400, "TDD", 38650),
    Band(41, 2496, 2690, "TDD", 39650), Band(66, 2110, 2200, "FDD", 66436),
)}
REACHABLE = [n for n, b in BANDS.items() if b.low >= LOWEST_MHZ and b.high <= HIGHEST_MHZ]


class Tuning(NamedTuple):
    band: int
    lo_mhz: int
    from_khz: int   # carriers to look for with this tuning
    to_khz: int


def plan(band: Band) -> list[Tuning]:
    """Tunings (whole MHz) that cover every possible carrier of the band, evenly spread."""
    first, last = band.low * 1000 + 700, band.high * 1000 - 700     # the narrowest cell is 1.4 MHz wide
    n = -(-(last - first) // (2 * HALF_SPAN_KHZ - 1000))            # 1 MHz less: room for rounding to whole MHz
    width = (last - first) / n
    out = []
    for i in range(n):
        a, b = first + i * width, first + (i + 1) * width
        out.append(Tuning(band.number, round((a + b) / 2000), int(-(-a // 100) * 100), int(b // 100 * 100)))
    return out


def earfcn(band: int, khz: int) -> int:
    b = BANDS[band]
    return b.earfcn + round((khz - b.low * 1000) / 100)


# Every LTE band's downlink: its number, its edges in MHz, the EARFCN of the lower one (36.101 tables 5.5-1 and 5.7.3-1). For the
# carriers cells name; BANDS has those to scan and to locate with.
DOWNLINK = (
    (1, 2110, 2170, 0), (2, 1930, 1990, 600), (3, 1805, 1880, 1200), (4, 2110, 2155, 1950), (5, 869, 894, 2400),
    (6, 875, 885, 2650), (7, 2620, 2690, 2750), (8, 925, 960, 3450), (9, 1844.9, 1879.9, 3800), (10, 2110, 2170, 4150),
    (11, 1475.9, 1495.9, 4750), (12, 729, 746, 5010), (13, 746, 756, 5180), (14, 758, 768, 5280), (17, 734, 746, 5730),
    (18, 860, 875, 5850), (19, 875, 890, 6000), (20, 791, 821, 6150), (21, 1495.9, 1510.9, 6450), (22, 3510, 3590, 6600),
    (23, 2180, 2200, 7500), (24, 1525, 1559, 7700), (25, 1930, 1995, 8040), (26, 859, 894, 8690), (27, 852, 869, 9040),
    (28, 758, 803, 9210), (29, 717, 728, 9660), (30, 2350, 2360, 9770), (31, 462.5, 467.5, 9870), (32, 1452, 1496, 9920),
    (33, 1900, 1920, 36000), (34, 2010, 2025, 36200), (35, 1850, 1910, 36350), (36, 1930, 1990, 36950), (37, 1910, 1930, 37550),
    (38, 2570, 2620, 37750), (39, 1880, 1920, 38250), (40, 2300, 2400, 38650), (41, 2496, 2690, 39650), (42, 3400, 3600, 41590),
    (43, 3600, 3800, 43590), (44, 703, 803, 45590), (45, 1447, 1467, 46590), (46, 5150, 5925, 46790), (47, 5855, 5925, 54540),
    (48, 3550, 3700, 55240), (49, 3550, 3700, 56740), (50, 1432, 1517, 58240), (51, 1427, 1432, 59090), (52, 3300, 3400, 59140),
    (53, 2483.5, 2495, 60140), (65, 2110, 2200, 65536), (66, 2110, 2200, 66436), (67, 738, 758, 67336), (68, 753, 783, 67536),
    (69, 2570, 2620, 67836), (70, 1995, 2020, 68336), (71, 617, 652, 68586), (72, 461, 466, 68936), (73, 460, 465, 68986),
    (74, 1475, 1518, 69036), (75, 1432, 1517, 69466), (76, 1427, 1432, 70316), (85, 728, 746, 70366),
)


def carrier(earfcn: int) -> tuple[int, int] | None:
    """The band and the frequency in kHz of a downlink EARFCN; None: of no band in the table."""
    for band, low, high, first in DOWNLINK:
        if first <= earfcn < first + round((high - low) * 10):
            return band, round(low * 1000) + 100 * (earfcn - first)
    return None
