# SPDX-License-Identifier: AGPL-3.0-or-later
"""The log of a Pico W that observes on its own (pico/logger.c): setting it up, reading it, and when each entry was.

The Pico has no clock that runs without power. It counts the seconds since its start; a computer that talks to it tells it the time, and that is in the
log, too. From one start to the next nobody knows how long it was off. But starts follow each other: one cannot have begun before the last entry
of the one before, nor so late that the next one would overlap. So an entry has an earliest and a latest time, and they are the same if the time was
told in the same start."""

import getpass
import json
import re
import struct
import sys
import time
import urllib.error
import urllib.request
from dataclasses import dataclass, field
from pathlib import Path
from urllib.parse import urlsplit

from . import bands, operators, pico, picoscan

BEGIN, SEEN, CLOCK, TROUBLE, NAMED, RESTED, HANDED = 1, 2, 3, 4, 5, 6, 7
MISSING, UNCONFIRMED, CLEAR, APART, KNOWN = 1 << 15, 1 << 14, 1 << 13, 1 << 12, 1 << 11
SECTOR = 4096
KEYS = Path.home() / ".config/pi5-lte-scan"
AT_ONCE = 100          # observations: more could take longer than Cloudflare's free plan allows for one request, 10 ms


@dataclass
class Entry:
    kind: int
    boot: int
    seconds: int
    said: dict = field(default_factory=dict)
    earliest: float | None = None       # seconds since 1970
    latest: float | None = None


def decode(kind: int, body: bytes) -> Entry | None:
    """pico/log.h. None: of a kind that this version does not know."""
    if len(body) < 6:
        return None
    entry = Entry(kind, *reversed(struct.unpack_from("<IH", body)))
    if kind == BEGIN:
        entry.said = {"why": {1: "started anew, as it did not come to an end", 2: "the log begins here: it has been erased"}.get(body[6], "switched on")}
    elif kind == CLOCK:
        entry.said = {"unix": struct.unpack_from("<I", body, 8)[0]}
    elif kind == TROUBLE:
        entry.said = {"trouble": body[6:].decode("ascii", "replace")}
    elif kind == SEEN:
        took, band, moved, count, mv, tenth_ma = struct.unpack_from("<HHBBHh", body, 6)
        cells = []
        for k in range(count):
            carrier, pci, snr, level, after = struct.unpack_from("<HHbBH", body, 16 + 8 * k)
            cell = {"khz": 100 * carrier, "pci": pci & 0x1FF}
            if pci & MISSING:
                cell["missing"] = True
            else:
                cell |= {"snr": snr / 2, "level": level} | ({} if pci & APART else {"after_us": after / 10}) | ({"unconfirmed": True} if pci & UNCONFIRMED else {}) | ({"known": True} if pci & KNOWN else {})
            cells.append(cell)
        entry.said = {"took_s": took / 10, "band": band / 1000, "moved": bool(moved & 1), "cells": cells} | ({"brief": True} if moved & 2 else {})
        if mv:
            entry.said |= {"battery_mv": mv, "battery_ma": tenth_ma / 10}
    elif kind == NAMED:
        carrier, pci, mcc, mnc, digits, band, cell_id, tac, prb, ports = struct.unpack_from("<4HBBIHBB", body, 6)
        entry.said = {"khz": 100 * carrier, "pci": pci, "plmn": f"{mcc:03}-{mnc:0{digits}}", "tac": tac, "cell_id": cell_id, "band": band, "prb": prb, "ports": ports}
    elif kind == RESTED:
        mv, tenth_ma, slept = struct.unpack_from("<HhH", body, 6)
        entry.said = {"battery_mv": mv, "battery_ma": tenth_ma / 10, "slept_s": slept}
    elif kind == HANDED:
        entry.said = dict(zip(("start", "up_to_s"), struct.unpack_from("<HI", body, 6)))
    else:
        return None
    return entry


def name(entries: list[Entry]) -> list[Entry]:
    """Which cell each one is: what the last message read before says about this carrier and number, if the Pico still held it to be true."""
    names = {}
    for e in entries:
        if e.kind == NAMED:
            names[e.said["khz"], e.said["pci"]] = {k: e.said[k] for k in ("plmn", "tac", "cell_id")}
        for c in e.said.get("cells", ()):
            if c.pop("known", False):
                c.update(names.get((c["khz"], c["pci"]), {}))
    return entries


def date(entries: list[Entry]) -> list[Entry]:
    """Gives every entry its earliest and latest time."""
    starts, last = [], None
    for e in entries:
        if e.boot != last:
            starts.append([])
            last = e.boot
        starts[-1].append(e)
    zeros = []          # for each start: when its second 0 was at the earliest and at the latest; for those that were told: both the same
    for start in starts:
        told = [e.said["unix"] - e.seconds for e in start if e.kind == CLOCK]
        zeros.append([told[-1], told[-1]] if told else [None, None])
    for k in range(1, len(starts)):
        if zeros[k][0] is None and zeros[k - 1][0] is not None:
            zeros[k][0] = zeros[k - 1][0] + starts[k - 1][-1].seconds
    for k in range(len(starts) - 2, -1, -1):
        if zeros[k][1] is None and zeros[k + 1][1] is not None:
            zeros[k][1] = zeros[k + 1][1] - starts[k][-1].seconds
    for start, (early, late) in zip(starts, zeros):
        told = [(e.seconds, e.said["unix"] - e.seconds) for e in start if e.kind == CLOCK]
        for e in start:
            if told:            # its crystal is off by some seconds a day: between two times it has been told, by a share of the difference
                before = [t for t in told if t[0] <= e.seconds][-1:] or told[:1]
                after = [t for t in told if t[0] >= e.seconds][:1] or told[-1:]
                (a, za), (b, zb) = before[0], after[0]
                e.earliest = e.latest = e.seconds + (za if a == b else za + (zb - za) * (e.seconds - a) / (b - a))
            else:
                e.earliest = None if early is None else early + e.seconds
                e.latest = None if late is None else late + e.seconds
    return entries


def batch(name: str, entries: list[Entry]) -> dict:
    """What a server would get: only what was observed."""
    out = []
    for e in entries:
        if e.kind != SEEN:
            continue
        cells = [{"earfcn": bands.earfcn(7, c["khz"]), **{k: v for k, v in c.items() if k != "khz"}} for c in e.said["cells"]]
        out.append({"timestamp": None if e.earliest is None else round(e.earliest), "timestamp_latest": None if e.latest is None else round(e.latest),
                    "start": e.boot, "seconds": e.seconds, "took_s": e.said["took_s"],
                    **{k: e.said[k] for k in ("moved", "brief", "battery_mv", "battery_ma") if e.said.get(k)}, "cells": cells})
    return {"device": name, "observations": out}


def moment(e: Entry) -> str:
    def text(t, form="%d %b %H:%M:%S"):
        return time.strftime(form, time.localtime(t))
    if e.earliest is None and e.latest is None:
        return f"start {e.boot}, {e.seconds} s"
    if e.earliest is None:
        return f"until {text(e.latest)}"
    if e.latest is None:
        return f"from {text(e.earliest)}"
    if e.latest - e.earliest < 2:
        return text(e.earliest)
    return f"{text(e.earliest)} to {text(e.latest, '%H:%M:%S' if e.latest - e.earliest < 43200 else '%d %b %H:%M:%S')}"


def power(said: dict) -> str:
    """No percentage: how full a cell is does not follow from its voltage alone, least of all while it is charged"""
    ma = said["battery_ma"]
    if abs(ma) < 1:
        return f"{said['battery_mv'] / 1000:.2f} V, no current"
    return f"{said['battery_mv'] / 1000:.2f} V, {abs(ma):.0f} mA {'into' if ma > 0 else 'out of'} the battery"


def usage(entries: list[Entry], every_s: int) -> dict | None:
    """What the battery gave, as far as it was not being charged: for an observation, for one whose cells said who they are, and asleep. None: too little to tell.

    The board's chip may be off by some mA. That does not matter for an observation, but for the sleep it does."""
    seen = [e.said for e in entries if e.kind == SEEN and e.said.get("battery_ma", 0) < -1]
    if len(seen) < 3:
        return None
    mah = [-s["battery_ma"] * s["took_s"] / 3600 for s in seen]
    named = sum(any("plmn" in c for c in s["cells"]) for s in seen)
    out = {"observations": len(seen), "took_s": sum(s["took_s"] for s in seen) / len(seen), "mah_each": sum(mah) / len(seen),
           "joule_each": sum(m * 3.6 * s["battery_mv"] / 1000 for m, s in zip(mah, seen)) / len(seen)}
    out["ma"] = out["mah_each"] * 3600 / out["took_s"]
    if named:
        out["mah_each_named"] = sum(mah) / named
    rests = [-e.said["battery_ma"] for e in entries if e.kind == RESTED and e.said["battery_ma"] <= 1]
    if rests:
        out["asleep_ma"] = max(0.0, sum(rests) / len(rests))
        if every_s:
            out["mean_ma"] = (out["mah_each"] * 3600 + out["asleep_ma"] * max(0, every_s - out["took_s"])) / max(every_s, out["took_s"])
    return out


def in_words(u: dict, every_s: int) -> str:
    text = f"battery: {u['mah_each']:.2f} mAh or {u['joule_each']:.0f} J for an observation ({u['took_s']:.0f} s at {u['ma']:.0f} mA, mean of {u['observations']})"
    if "mah_each_named" in u and u["mah_each_named"] > 1.005 * u["mah_each"]:
        text += f", {u['mah_each_named']:.2f} mAh for each with a cell's identity"
    if "asleep_ma" in u:
        text += f"; asleep about {u['asleep_ma']:.0f} mA"
    if "mean_ma" in u:
        text += f". One every {every_s} s takes {u['mean_ma']:.1f} mA: 1000 mAh would last {1000 / u['mean_ma']:.0f} h"
    return text


def table(entries: list[Entry]) -> None:
    for e in entries:
        if e.kind == SEEN:
            heard = [c for c in e.said["cells"] if "missing" not in c]
            what = "  ".join(f"{c['khz'] / 1000:.1f}/{c['pci']}{'?' if 'unconfirmed' in c else ''} {operators.name([c['plmn']]) + ' ' if 'plmn' in c else ''}{c['snr']:+.0f} dB" for c in heard) or "no cell"
            if "battery_mv" in e.said:
                what += f"  [{power(e.said)}]"
            if "brief" in e.said:
                what += "  (a short look)"
            if e.said["moved"]:
                what += "  (all known ones are missing: another place)"
        elif e.kind == BEGIN:
            what = e.said["why"]
        elif e.kind == TROUBLE:
            what = "trouble: " + e.said["trouble"]
        elif e.kind == HANDED:
            what = "uploaded by the Pico itself"
        else:
            continue
        print(f"{moment(e):<32} {what}")


def talk(line, command: str, seconds: float = 10) -> list[dict]:
    return [s for s in line.ask(command, seconds) if "done" not in s]


def read(line) -> tuple[dict, list[Entry]]:
    """The settings, and all entries with their times"""
    status = talk(line, "status")[0]
    entries = [decode(s["kind"], bytes.fromhex(s["hex"])) for s in talk(line, "log", 60 + status["used"] / 20000)]
    return status, name(date([e for e in entries if e]))


def key_of(device: str) -> str:
    """The device's key for the server, from a file that others cannot read"""
    path = KEYS / f"{device}.key"
    if not path.exists():
        raise SystemExit(f"no key for {device}: {path} is missing (see server/README.md)")
    if path.stat().st_mode & 0o077:
        raise SystemExit(f"others can read the key: chmod 600 {path}")
    return path.read_text().strip()


def set_wifi(line, url: str, every: int, country: str, device: str, say) -> None:
    """From now on the Pico uploads by itself. The password goes to the Pico alone: it is asked for here, not taken from the command line, where others could see it."""
    to = urlsplit(url)
    if to.scheme != "https" or to.path not in ("", "/") or not to.hostname or to.port:
        raise SystemExit("--wifi: the server's address, https://name")
    if not re.fullmatch("[A-Z]{2}", country) or not 0 <= every <= 10080:
        raise SystemExit("--country: two letters, such as DE or US; --wifi-every: 0 to 10080 minutes")
    if not device:
        raise SystemExit("--name: what the server calls this Pico (server/README.md)")
    key = key_of(device)
    say("The network's password will be in the Pico's flash as it is: whoever has the Pico can read it. A guest network is a good idea.")
    ssid = input("Name of the network (2.4 GHz): ")
    password = getpass.getpass("Password: ")
    if not 1 <= len(ssid.encode()) <= 32 or (password and not 8 <= len(password.encode()) <= 63):
        raise SystemExit("a network's name has 1 to 32 characters, its password 8 to 63")
    for what, text in (("ssid", ssid), ("password", password), ("host", to.hostname), ("key", key)):
        talk(line, f"wifi {what} {text.encode().hex()}")
    talk(line, f"wifi save {country} {every}")
    say(f"set. It uploads on its own every {every} minutes" if every else "set. It uploads when asked: log --send")


def send(line, port: str, say) -> None:
    """Asks the Pico for an upload now. It restarts for that, so it is gone from USB for a while."""
    before = len(talk(line, "log", 60))
    talk(line, "send")
    line.close()
    say("the Pico restarts with its Wi-Fi on; that may take up to two minutes")
    end = time.monotonic() + 150
    time.sleep(4)
    while time.monotonic() < end:
        time.sleep(1)
        try:
            with picoscan.connected(lambda _: None, "", port) as again:
                entries = [decode(s["kind"], bytes.fromhex(s["hex"])) for s in talk(again, "log", 60)[before:]]
                waiting = talk(again, "wifi")[0]["waiting"]
        except (pico.PicoError, OSError, IndexError):
            continue
        for e in entries:
            if e and e.kind == TROUBLE:
                raise SystemExit(f"it did not work: {e.said['trouble']}")
        return say(f"uploaded; {waiting} observations are left")
    raise SystemExit("the Pico has not come back")


def upload(url: str, said: dict, say) -> None:
    """To the server of server/. Sending the same again makes no doubles."""
    to = urlsplit(url)
    if to.scheme != "https" and to.hostname not in ("localhost", "127.0.0.1"):
        raise SystemExit("--upload: only to https://")
    key = key_of(said["device"])
    stored = without = 0
    for k in range(0, max(1, len(said["observations"])), AT_ONCE):
        body = json.dumps({"device": said["device"], "observations": said["observations"][k:k + AT_ONCE]}).encode()
        request = urllib.request.Request(url.rstrip("/") + "/api/observations", body, {
            "Authorization": f"Bearer {key}", "Content-Type": "application/json", "User-Agent": "pi5-lte-scan"})
        try:
            with urllib.request.urlopen(request, timeout=60) as r:
                answer = json.load(r)
        except urllib.error.HTTPError as e:
            raise SystemExit(f"the server refuses: {e.code} {e.read(300).decode('utf-8', 'replace')}") from None
        stored, without = stored + answer["stored"], without + answer["without_time"]
    say(f"{stored} observation{'s' * (stored != 1)} uploaded" + (f"; {without} without any time stay here" if without else ""))


def run(args, say) -> None:
    if args.name and not re.fullmatch(r"[A-Za-z0-9_.-]{1,15}", args.name):
        raise SystemExit("--name: up to 15 letters, digits, - _ .")
    if args.start is not None and not 30 <= args.start <= 86400:
        raise SystemExit("--start: 30 to 86400 seconds")
    with picoscan.connected(say, "", args.port) as line:
        talk(line, f"time {round(time.time())}")
        if args.start is not None or args.stop:
            old = talk(line, "status")[0]
            khz = [round(m * 10) * 100 for m in args.mhz] or old["khz"]
            talk(line, " ".join(map(str, ("every", f"{args.start or 0}/{args.full}", round(1000 * args.discover), args.name or old["name"] or "pico", *khz[:12]))))
            if args.stop:
                say("it observes no more; the log is still there")
            else:
                say(f"an observation every {args.start} s, as soon as nobody asks it over USB. It may be unplugged now")
                if args.full:
                    say(f"while it stays at a place, only a short look at the cells with a known identity, and all of it every {args.full} minutes")
                if not khz:
                    say("no carrier given: without any in its memory it first goes through the whole band, some minutes")
            return
        if args.wifi:
            return set_wifi(line, args.wifi, args.wifi_every, args.country, args.name or talk(line, "status")[0]["name"], say)
        if args.wifi_off:
            talk(line, "wifi off")
            return say("network, password and key are erased")
        if args.send:
            return send(line, args.port, say)
        if args.now:
            for said in line.ask("observe", 1200):
                if "message" in said:
                    say(f"{said['khz'] / 1000:.1f} MHz  PCI {said['pci']:3}  {operators.name([said['plmn']]) if 'plmn' in said else said['message']}")
                elif "pci" in said and "missing" not in said and "unconfirmed" not in said:
                    say(f"{said['khz'] / 1000:.1f} MHz  PCI {said['pci']:3}  {said['snr_db']:+5.1f} dB")
        status, entries = read(line)
        now = talk(line, "battery")
        if args.upload:
            upload(args.upload, batch(status["name"], entries), say)
        elif args.json:
            took = usage(entries, status["every_s"])
            print(json.dumps(batch(status["name"], entries) | (now[0] if now else {}) | ({"usage": took} if took else {})), flush=True)
        else:
            table(entries)
        sys.stdout.flush()
        seen = sum(e.kind == SEEN for e in entries)
        say(f"{seen} observation{'s' * (seen != 1)}; the log is {100 * status['used'] / status['room']:.0f} % full"
            + (f"; one every {status['every_s']} s" if status["every_s"] else "; it observes nothing on its own (--start)"))
        if now:
            say(f"now: {power(now[0])}")
        if took := usage(entries, status["every_s"]):
            say(in_words(took, status["every_s"]))
        if args.clear:
            say("erasing it")
            talk(line, "clear", 200)
