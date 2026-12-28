# SPDX-License-Identifier: AGPL-3.0-or-later
"""Commands to the Wi-Fi chip's firmware through the stock brcmfmac driver (its nl80211 vendor command), and the
firmware's sample collector: short snapshots of the received signal."""

import errno
import os
import socket
import struct

from . import bcm43430

# netlink
NLM_F_REQUEST, NLM_F_ACK, NLM_F_DUMP = 1, 4, 0x300
NLMSG_ERROR, NLMSG_DONE = 2, 3
GENL_ID_CTRL, CTRL_CMD_GETFAMILY, CTRL_ATTR_FAMILY_ID, CTRL_ATTR_FAMILY_NAME = 16, 3, 1, 2
NL80211_CMD_GET_INTERFACE, NL80211_CMD_VENDOR = 5, 103
ATTR_WIPHY, ATTR_IFINDEX, ATTR_IFTYPE = 1, 3, 5
IFTYPE_P2P_DEVICE = 10
ATTR_VENDOR_ID, ATTR_VENDOR_SUBCMD, ATTR_VENDOR_DATA = 195, 196, 197
BROADCOM_OUI, VNDR_CMDS_DCMD, BRCMF_NLATTR_DATA = 0x001018, 1, 2
# firmware commands
WLC_UP, WLC_SET_PASSIVE_SCAN, WLC_GET_VAR, WLC_SET_VAR = 2, 49, 262, 263
MAX_DCMD = 8192

COLLECT = struct.Struct("<B3xiHHbxHH2xIIBBBBBBBBH2xiI")      # wl_samplecollect_args_t, version 2
DATA = struct.Struct("<HHHHI")                               # wl_sampledata_t
MODE_RX_FILTERED = 17       # after the channel filter, one 32-bit word a sample: I low, Q high
MORE = 0x100


class DriverError(Exception):
    pass


def attr(kind: int, data: bytes) -> bytes:
    n = 4 + len(data)
    return struct.pack("<HH", n, kind) + data + bytes(-n % 4)


def attrs(data: bytes):
    at = 0
    while at + 4 <= len(data):
        n, kind = struct.unpack_from("<HH", data, at)
        if n < 4 or at + n > len(data):
            raise DriverError("broken netlink attribute")
        yield kind & 0x3FFF, data[at + 4:at + n]
        at += n + (-n % 4)


class Netlink:
    def __init__(self, sock=None):
        self.sock = sock or socket.socket(socket.AF_NETLINK, socket.SOCK_RAW, 16)   # generic netlink
        if sock is None:
            self.sock.bind((0, 0))
            self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1 << 20)
        self.sock.settimeout(10)
        self.seq = 0
        self.nl80211 = 0

    def close(self):
        self.sock.close()

    def request(self, family: int, cmd: int, payload: bytes, dump: bool = False) -> list[bytes]:
        """The attribute parts of all answers, up to the kernel's acknowledgement (dump: up to the end of the list)."""
        self.seq += 1
        body = struct.pack("<BBH", cmd, 1 if family == GENL_ID_CTRL else 0, 0) + payload
        flags = NLM_F_REQUEST | (NLM_F_DUMP if dump else NLM_F_ACK)
        self.sock.send(struct.pack("<IHHII", 16 + len(body), family, flags, self.seq, 0) + body)
        out = []
        while True:
            try:
                data = self.sock.recv(1 << 17)
            except socket.timeout:
                raise DriverError("the driver did not answer within 10 s") from None
            at = 0
            while at + 16 <= len(data):
                n, kind, _, seq, _ = struct.unpack_from("<IHHII", data, at)
                if n < 16 or at + n > len(data):
                    raise DriverError("broken netlink message")
                part, at = data[at + 16:at + n], at + n + (-n % 4)
                if seq != self.seq:
                    continue
                if kind == NLMSG_ERROR:
                    err = -struct.unpack_from("<i", part)[0]
                    if err:
                        raise OSError(err, os.strerror(err))
                    return out
                if kind == NLMSG_DONE:
                    return out
                out.append(part[4:])

    def family(self) -> int:
        if not self.nl80211:
            for part in self.request(GENL_ID_CTRL, CTRL_CMD_GETFAMILY, attr(CTRL_ATTR_FAMILY_NAME, b"nl80211\0")):
                for kind, data in attrs(part):
                    if kind == CTRL_ATTR_FAMILY_ID:
                        self.nl80211 = struct.unpack("<H", data[:2])[0]
            if not self.nl80211:
                raise DriverError("this kernel has no nl80211")
        return self.nl80211

    def interfaces(self) -> list[tuple[int, int]]:
        """Every Wi-Fi interface as (chip, type), those without a name in /sys/class/net included."""
        out = []
        for part in self.request(self.family(), NL80211_CMD_GET_INTERFACE, b"", dump=True):
            fields = dict(attrs(part))
            if ATTR_WIPHY in fields and ATTR_IFTYPE in fields:
                out.append(struct.unpack("<II", fields[ATTR_WIPHY] + fields[ATTR_IFTYPE]))
        return out


class Chip:
    """The firmware's commands on one interface."""
    # The small chip: words of samples in one answer; where the last recording's begin and end are; how many us beforehand it must know a time
    PIECE, TIMES, AHEAD = 2048, bcm43430.TIMES, 3500

    def __init__(self, ifindex: int, netlink: Netlink):
        self.ifindex, self.nl = ifindex, netlink

    def dcmd(self, cmd: int, data: bytes, size: int, set_: bool) -> bytes:
        head = struct.pack("<IiIII", cmd, size, 20, int(set_), 0)   # struct brcmf_vndr_dcmd_hdr
        payload = (attr(ATTR_IFINDEX, struct.pack("<I", self.ifindex)) + attr(ATTR_VENDOR_ID, struct.pack("<I", BROADCOM_OUI)) +
                   attr(ATTR_VENDOR_SUBCMD, struct.pack("<I", VNDR_CMDS_DCMD)) + attr(ATTR_VENDOR_DATA, head + data))
        try:
            parts = self.nl.request(self.nl.family(), NL80211_CMD_VENDOR, payload)
        except OSError as e:
            what = data.split(b"\0")[0].decode("ascii", "replace") if cmd in (WLC_GET_VAR, WLC_SET_VAR) else f"command {cmd}"
            why = e.strerror
            if e.errno == errno.EBADE and what != "bcmerrorstr":    # the driver's only code for "the firmware said no"
                try:
                    why = self.get("bcmerrorstr", size=64).split(b"\0")[0].decode("ascii", "replace") or why
                except DriverError:
                    pass
            raise DriverError(f"the firmware refused to {'set' if set_ else 'get'} '{what}': {why}") from None
        out = b""
        for part in parts:
            for kind, value in attrs(part):
                if kind == ATTR_VENDOR_DATA:
                    out += b"".join(v for k, v in attrs(value) if k == BRCMF_NLATTR_DATA)
        return out

    def get(self, name: str, params: bytes = b"", size: int = MAX_DCMD) -> bytes:
        return self.dcmd(WLC_GET_VAR, name.encode() + b"\0" + params, size, False)

    def set(self, name: str, value: int) -> None:
        data = name.encode() + b"\0" + struct.pack("<I", value)
        self.dcmd(WLC_SET_VAR, data, len(data), True)

    def set_country(self, code: str) -> None:
        """Decides which channels the firmware accepts. Revision -1: the newest it has."""
        self.dcmd(WLC_SET_VAR, b"country\0" + struct.pack("<4si4s", code.encode(), -1, code.encode()), 20, True)

    def command(self, cmd: int, value: int) -> None:
        self.dcmd(cmd, struct.pack("<I", value), 4, True)

    def version(self) -> str:
        return self.get("ver", size=512).split(b"\0")[0].decode("ascii", "replace").strip()

    def look(self, what: int, first: int, count: int) -> tuple[int, ...]:
        """The small chip with firmware-src/bcm43430.c. what: 1 memory (first: an address), 2 PHY registers, 3 radio registers."""
        request = COLLECT.pack(0, 0, 2, COLLECT.size, what, 0, 0, 0, first, 0, 0, 0, 0, 0, 0, 0, 0, count, 0, 0)
        return struct.unpack(f"<{count}I", self.get("sample_collect", request)[:4 * count])

    def record(self, words: int, select: tuple[int, int], first: int = 0, count: int | None = None, begin: int = 0) -> bytes:
        """The same: records words (0: nothing new), beginning at that microsecond of the chip's clock (0: now), and returns count
        of them from first."""
        count, out, at = words if count is None else count, b"", first
        while len(out) < 4 * count or not out:
            n = min(self.PIECE, count - len(out) // 4)
            request = COLLECT.pack(0, begin, 2, COLLECT.size, 0, 5000, 0, words if at == first else 0, at, 0, 0, 0, 0, 0, 0, *select, n, 0, 0)
            out += self.get("sample_collect", request)[:4 * n]
            at += n
            if len(out) < 4 * (at - first):
                raise DriverError("the capture's answer is too short")
        return out

    def tune(self, channel: int) -> None:
        """A 20 MHz wide 2.4 GHz channel."""
        self.set("chanspec", 0x1000 | channel)
        got = struct.unpack_from("<I", self.get("chanspec", size=64))[0]
        if got & 0xFFFF != 0x1000 | channel:
            raise DriverError(f"the chip is on channel setting {got:#x}, not on channel {channel}")

    def awake(self) -> None:
        """After 20 ms without a request the kernel lets the connection to the chip sleep, and the next one takes 3 ms longer."""
        self.get("chanspec", size=64)

    def snapshot(self, channel: int, us: int = 800) -> bytes:
        """us microseconds at 20 samples each, 4 bytes a sample. The buffer holds 16384 samples, 40960 with the patch for
        long captures. The firmware waits for the end in steps of 10 us."""
        request = COLLECT.pack(0, 0, 2, COLLECT.size, 0, us // 10 + 20, MODE_RX_FILTERED, us // 2, us - us // 2,
                               0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0)
        head = self.get("sample_collect", request)
        if len(head) < 36:
            raise DriverError("the capture's answer is too short")
        version, _, tag, _, _ = DATA.unpack_from(head)
        word = struct.unpack_from("<I", head, 32)[0]    # what the firmware thinks: MHz / 100, MHz % 100, 1, width
        mhz = 100 * (word >> 24) + (word >> 16 & 0xFF)
        if version != 1 or tag != 1 or mhz != 2407 + 5 * channel:
            raise DriverError(f"unexpected capture answer (version {version}, tag {tag}, {mhz} MHz)")
        out, seq = [], 0
        for _ in range(64):
            part = self.get("sample_data", DATA.pack(1, DATA.size, 2, MAX_DCMD, seq))
            _, _, _, length, flag = DATA.unpack_from(part)
            if length > len(part) - DATA.size or length % 4 or flag & 0xFF != seq + 1:
                raise DriverError("unexpected sample data")
            out.append(part[DATA.size:DATA.size + length])
            seq = flag & 0xFF
            if not flag & MORE:
                return b"".join(out)
        raise DriverError("the sample data does not end")
