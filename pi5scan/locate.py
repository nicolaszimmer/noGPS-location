# SPDX-License-Identifier: AGPL-3.0-or-later
"""A rough position from the cells heard, offline. The base station (the upper 20 bits of the cell identity) is looked up in
a file with every station of a country; the position is the point nearest to all stations heard: their geometric median,
which one wrong entry does not pull away as it would an average.

A station takes 8 bytes, sorted, so that a microcontroller can search the file in its flash:
    bits 63-58 network (index into the header's list), 57-38 station, 37-21 latitude, 20-3 longitude, 2-0 class
Header, 512 bytes: magic, number of stations, south, west, height, width of the country's frame in degrees, then the networks
as text ("262-01 262-02 ...")."""

import lzma
import struct
from bisect import bisect_left
from dataclasses import dataclass
from heapq import nsmallest
from itertools import islice, product
from math import cos, floor, hypot, radians, sqrt
from pathlib import Path

HEADER = struct.Struct("<8sIffff484s")
MAGIC = b"LTECELL1"
LAT_BITS, LON_BITS = 17, 18
CELLS = Path(__file__).resolve().parent.parent / "cells"
COUNTRIES = {"262": "DE", "232": "AT", "228": "CH", "234": "GB", "235": "GB", **{str(m): "US" for m in range(310, 317)}}

# The class of a station: how far its cells' positions in the database lie from their median, m. And within how many metres
# of the station a phone that hears it is in 68 % of cases (Edinburgh, band 7; see research/README.md).
SPREAD = (200, 400, 700, 1200, 2000, 3000, 8000)
REACH = (430, 430, 720, 1100, 2000, 2700, 5500)
M_PER_DEG = 111195.0
SPARSE = 8000        # m: farther away the third nearest station does not count, see Stations.spacing


@dataclass(frozen=True)
class Station:
    network: str
    number: int
    lat: float
    lon: float
    reach: int      # m


@dataclass(frozen=True)
class Fix:
    lat: float
    lon: float
    radius: int     # m; the true position is inside in about 68 % of cases
    stations: tuple[Station, ...]


class LocateError(Exception):
    pass


def pack(networks: list[str], frame: tuple[float, float, float, float], stations: list[tuple[int, int, float, float, int]]) -> bytes:
    """The file. A station: index of its network, number, latitude, longitude, class."""
    south, west, height, width = frame
    names = " ".join(networks).encode()
    if len(networks) > 64 or len(names) > 484:
        raise LocateError("too many networks")
    keys = sorted(net << 58 | number << 38 | min(int((lat - south) / height * 2**LAT_BITS), 2**LAT_BITS - 1) << 21
                  | min(int((lon - west) / width * 2**LON_BITS), 2**LON_BITS - 1) << 3 | cls
                  for net, number, lat, lon, cls in stations)
    return HEADER.pack(MAGIC, len(keys), south, west, height, width, names) + struct.pack(f"<{len(keys)}Q", *keys)


class Stations:
    """One country's file."""

    def __init__(self, data: bytes):
        magic, count, self.south, self.west, self.height, self.width, names = HEADER.unpack_from(data)
        if magic != MAGIC or len(data) != HEADER.size + 8 * count:
            raise LocateError("not a station file")
        self.networks = names.rstrip(b"\0").decode().split()
        self.keys = memoryview(data)[HEADER.size:].cast("Q")
        self.dense, self.tiles = {}, {}

    def find(self, network: str, number: int) -> Station | None:
        if network not in self.networks:
            return None
        key = self.networks.index(network) << 20 | number
        at = bisect_left(self.keys, key << 38)
        if at == len(self.keys) or self.keys[at] >> 38 != key:
            return None
        k = self.keys[at]
        return Station(network, number, self.south + ((k >> 21 & 2**LAT_BITS - 1) + 0.5) / 2**LAT_BITS * self.height,
                       self.west + ((k >> 3 & 2**LON_BITS - 1) + 0.5) / 2**LON_BITS * self.width, REACH[k & 7])


    def spacing(self, network: str, lat: float, lon: float) -> float:
        """How densely the stations of a network stand at a place: m to the third nearest one. As in server/src/locate.js, and the same for some 280 m around"""
        a, b = floor(lat * 400 + 0.5), floor(lon * 260 + 0.5)
        if (network, a, b) not in self.dense:
            lat, lon, i, j = a / 400, b / 260, a // 80, b // 80
            east = M_PER_DEG * cos(radians(lat))
            if (network, i, j) not in self.tiles:
                net = self.networks.index(network) if network in self.networks else None
                keys = self.keys[bisect_left(self.keys, net << 58):bisect_left(self.keys, net + 1 << 58)] if net is not None else ()
                places = ((self.south + ((k >> 21 & 2**LAT_BITS - 1) + 0.5) / 2**LAT_BITS * self.height, self.west + ((k >> 3 & 2**LON_BITS - 1) + 0.5) / 2**LON_BITS * self.width) for k in keys)
                up, side = SPARSE / M_PER_DEG, SPARSE / east
                self.tiles[network, i, j] = [p for p in places if i / 5 - up < p[0] < (i + 1) / 5 + up and j * 4 / 13 - side < p[1] < (j + 1) * 4 / 13 + side]
            near = nsmallest(3, (((la - lat) * M_PER_DEG) ** 2 + ((lo - lon) * east) ** 2 for la, lo in self.tiles[network, i, j]))
            self.dense[network, a, b] = min(SPARSE, max(100, sqrt(near[2]))) if len(near) > 2 else SPARSE
        return self.dense[network, a, b]


def load(network: str, folder: Path = CELLS) -> Stations | None:
    """The file for a network code's country, your own (research/build_cells.py --newer) before the one that comes with this. None if there is none."""
    country = COUNTRIES.get(network.partition("-")[0])
    path = next((p for p in (folder / "own" / f"{country}.bin.xz", folder / f"{country}.bin.xz") if p.exists()), None)
    return Stations(lzma.decompress(path.read_bytes())) if country and path else None


def combine(heard: list[list[Station]]) -> Fix | None:
    """The position. Per base station heard: the entries it may be (one that several networks share can have several)."""
    if not heard:
        return None
    lat0, lon0 = heard[0][0].lat, heard[0][0].lon
    east = M_PER_DEG * cos(radians(lat0))
    points = [[((s.lon - lon0) * east, (s.lat - lat0) * M_PER_DEG, s) for s in entries] for entries in heard]

    def median(chosen):
        """Weiszfeld's method; a surer station counts more. And how badly the stations fit it."""
        x = y = 0.0
        for step in range(40):
            weights = [1.0 / s.reach / (max(hypot(px - x, py - y), 30.0) if step else 1.0) for px, py, s in chosen]
            total = sum(weights)
            x, y = (sum(w * p[i] for w, p in zip(weights, chosen)) / total for i in (0, 1))
        return x, y, sum(hypot(px - x, py - y) / s.reach for px, py, s in chosen)

    # One base station, several entries: those that agree best with the other stations
    choices = list(islice(product(*points), 64))
    chosen = min(choices, key=lambda c: (median(c)[2] if len(points) > 1 else 0, sum(s.reach for _, _, s in c)))
    x, y, _ = median(chosen)
    # Stations that agree make it surer, up to a point: they share roofs, and the database is what it is.
    near = min(s.reach for _, _, s in chosen)
    apart = sorted(hypot(px - x, py - y) for px, py, _ in chosen)[len(chosen) // 2]
    radius = hypot(near, apart / 2) if len(chosen) > 1 else near
    return Fix(lat0 + y / M_PER_DEG, lon0 + x / east, int(round(radius, -1)), tuple(s for _, _, s in chosen))


def locate(cells: list[dict], folder: Path = CELLS) -> tuple[Fix | None, list[str]]:
    """From scan results with "plmn" and "cell_id". Also: the stations not in the files."""
    files, heard, unknown = {}, {}, []
    for c in cells:
        if "plmn" not in c:
            continue
        number, entries = c["cell_id"] >> 8, []
        for network in c["plmn"]:
            mcc = network.partition("-")[0]
            if mcc not in files:
                files[mcc] = load(network, folder)
            found = files[mcc].find(network, number) if files[mcc] else None
            if found:
                entries.append(found)
        if entries:
            heard[c["plmn"][0], number] = entries
        else:
            unknown.append(f"{c['plmn'][0]} {number}")
    return combine(list(heard.values())), unknown


def distance(lat1: float, lon1: float, lat2: float, lon2: float) -> float:
    """In metres; for short distances."""
    return hypot((lat1 - lat2) * M_PER_DEG, (lon1 - lon2) * M_PER_DEG * cos(radians((lat1 + lat2) / 2)))
