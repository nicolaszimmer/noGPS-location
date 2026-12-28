# SPDX-License-Identifier: AGPL-3.0-or-later
"""The Pi's Wi-Fi: checks before it is taken over, the change to the patched firmware, and the way back.

Nothing here survives a reboot: the firmware lives in the chip's RAM, and the driver gets its path as a one-time module
parameter. The files under /lib/firmware/pi5-lte-scan are used only through that parameter."""

import os
import re
import shutil
import subprocess
import time
from dataclasses import dataclass
from pathlib import Path

from . import driver

NET = Path("/sys/class/net")
FIRMWARE = Path("/lib/firmware")
NAME = "pi5-lte-scan"
NM_CONF = Path(f"/run/NetworkManager/conf.d/90-{NAME}.conf")


class WifiError(Exception):
    pass


@dataclass(frozen=True)
class Kind:
    """A Wi-Fi chip and the computers with it."""
    file: str                   # the kernel's name for its firmware
    models: tuple[str, ...]     # how /proc/device-tree/model begins
    names: str
    needs_clm: bool = True


PI5 = Kind("brcmfmac43455-sdio", ("Raspberry Pi 5", "Raspberry Pi Compute Module 5"), "a Raspberry Pi 5")
SMALL = Kind("brcmfmac43430-sdio", ("Raspberry Pi Zero 2 W", "Raspberry Pi Zero W", "Raspberry Pi 3 Model B Rev"),
             "a Raspberry Pi Zero 2 W, Zero W or 3B", needs_clm=False)


def run(*cmd: str, check: bool = True) -> str:
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=60)
    except FileNotFoundError:
        if check:
            raise WifiError(f"'{cmd[0]}' is missing") from None
        return ""
    except subprocess.TimeoutExpired:
        raise WifiError(f"'{' '.join(cmd)}' does not finish") from None
    if check and r.returncode:
        raise WifiError(f"'{' '.join(cmd)}' failed: {r.stderr.strip() or r.stdout.strip()}")
    return r.stdout


def model() -> str:
    try:
        return Path("/proc/device-tree/model").read_text().strip("\0\n ")
    except OSError:
        return "unknown computer"


def interface() -> str | None:
    """The network interface of the onboard chip."""
    for dev in sorted(NET.glob("*")) if NET.exists() else []:
        if (dev / "device/driver").exists() and (dev / "device/driver").resolve().name == "brcmfmac":
            return dev.name
    return None


def modules() -> list[str]:
    """The driver's modules, those that use it first."""
    names = [line.split()[0] for line in Path("/proc/modules").read_text().splitlines()]
    return sorted((n for n in names if n.startswith("brcmfmac")), key=lambda n: n == "brcmfmac")


def scanner_loaded() -> bool:
    """Does the driver run with the scanner's firmware?"""
    try:
        return Path("/sys/module/brcmfmac/parameters/alternative_fw_path").read_text().strip().strip("/") == NAME
    except OSError:
        return False


def p2p_device_exists(ifname: str) -> bool:
    """wpa_supplicant makes a second, unnamed interface on the chip (Wi-Fi Direct). As long as it is there,
    wpa_supplicant has not let go."""
    netlink = driver.Netlink()
    try:
        return (int((NET / ifname / "phy80211/index").read_text()), driver.IFTYPE_P2P_DEVICE) in netlink.interfaces()
    finally:
        netlink.close()


def kernel_log() -> str:
    """What the kernel last said about the Wi-Fi driver, for error messages."""
    lines = [x for x in run("dmesg", check=False).splitlines()
             if re.search(r"brcm|cfg80211|Oops|Unable to handle|mmc1", x)]
    return "\nlast kernel messages:\n  " + "\n  ".join(lines[-15:]) if lines else ""


def unload() -> None:
    """The driver out of the kernel. NetworkManager must have been told to let go of the interface before.

    Not while wpa_supplicant is still letting go: many kernels crash then (CVE-2026-99061, fixed in 6.12.113 and 6.18.57),
    and until the next reboot there is no Wi-Fi."""
    ifname = interface()
    if ifname:
        for _ in range(80):
            if not p2p_device_exists(ifname):
                break
            time.sleep(0.25)
        else:
            raise WifiError("wpa_supplicant does not let go of the Wi-Fi chip; the driver stays untouched")
        run("ip", "link", "set", ifname, "down", check=False)
        time.sleep(1)
    said = []
    for name in modules():
        try:
            run("modprobe", "-r", name)
        except WifiError as e:
            said.append(str(e))
    if modules():
        raise WifiError("the Wi-Fi driver does not unload: " + "; ".join(said) + kernel_log())


def radio_file(kind: str, chip: Kind = PI5) -> Path | None:
    """A file the Pi's normal firmware comes with. "txt": the board's radio settings. "clm_blob": the channels allowed in
    each country; the manufacturing firmware needs it, too, its own table is empty."""
    compatible = Path("/proc/device-tree/compatible")
    boards = compatible.read_text().split("\0") if compatible.exists() else []
    for name in [f"{chip.file}.{b}.{kind}" for b in boards if b] + [f"{chip.file}.{kind}"]:
        if (FIRMWARE / "brcm" / name).is_file():
            return FIRMWARE / "brcm" / name
    return None


def need_root() -> None:
    if os.geteuid() != 0:
        raise WifiError("needs root: run it with sudo")


def default_interfaces() -> set[str]:
    """The interfaces with a way to the internet. A route over an unplugged cable ('linkdown') is none."""
    out = set()
    for family in ("-4", "-6"):
        for line in run("ip", family, "-o", "route", "show", "default", check=False).splitlines():
            words = line.split()
            if "linkdown" not in words:
                out |= {b for a, b in zip(words, words[1:]) if a == "dev"}
    return out


def ssh_address() -> str | None:
    """The Pi's own address in the user's SSH session, None without one. sudo drops SSH_CONNECTION from the environment,
    so this also looks in the programs above this one, up to the login shell."""
    value, pid = os.environ.get("SSH_CONNECTION", ""), os.getppid()
    while not value and pid > 1:
        try:
            for item in Path(f"/proc/{pid}/environ").read_bytes().split(b"\0"):
                if item.startswith(b"SSH_CONNECTION="):
                    value = item.partition(b"=")[2].decode("ascii", "replace")
            pid = int(Path(f"/proc/{pid}/stat").read_text().rpartition(")")[2].split()[1])
        except OSError:
            break
    fields = value.split()      # client, its port, server, its port
    return fields[2].partition("%")[0] if len(fields) == 4 else None


def problems(ifname: str | None, chip: Kind = PI5, alone: bool = False) -> list[str]:
    """Why the scan must not start; empty if it may. alone: it runs on its own and may cut the user's connection."""
    out = []
    if not model().startswith(chip.models):
        out.append(f"this is not {chip.names} but: {model()}")
    if ifname is None:
        out.append("no onboard Wi-Fi interface found (is Wi-Fi switched off in config.txt?)")
        return out
    for kind in ("txt", "clm_blob") if chip.needs_clm else ("txt",):
        if radio_file(kind, chip) is None:
            out.append(f"no {chip.file}.{kind} in /lib/firmware/brcm")
    for kill in Path("/sys/class/rfkill").glob("rfkill*"):
        if (kill / "type").read_text().strip() == "wlan" and "1" in ((kill / "soft").read_text() + (kill / "hard").read_text()):
            out.append("Wi-Fi is blocked: 'sudo rfkill unblock wifi' first")
    # Losing the connection the user works over
    if default_interfaces() == {ifname} and not alone:
        out.append(f"the internet connection runs over {ifname} alone: connect Ethernet, the Wi-Fi is off during the scan")
    address = ssh_address()
    if address and not alone and f" {address}/" in run("ip", "-o", "addr", "show", "dev", ifname, check=False):
        out.append(f"your SSH session runs over {ifname} ({address}): it would be cut off. Connect to the Ethernet address")
    # Programs that could start a Wi-Fi scan, and with it transmit, on the foreign frequency
    for proc in Path("/proc").glob("[0-9]*"):
        try:
            cmd = (proc / "cmdline").read_bytes().split(b"\0")
        except OSError:
            continue
        prog = os.path.basename(cmd[0]).decode("ascii", "replace")
        if prog in ("iwd", "hostapd", "dhcpcd") or (prog == "wpa_supplicant" and any(ifname.encode() in a for a in cmd[1:])):
            out.append(f"{prog} (process {proc.name}) manages the Wi-Fi: stop it first")
    return out


class Radio:
    """The chip under the scanner's control: load() a patched firmware, as often as needed. On the way out the normal
    Wi-Fi comes back."""

    def __init__(self, say=print, chip: Kind = PI5, alone: bool = False):
        self.say, self.taken, self.kind, self.alone = say, False, chip, alone
        self.dir = FIRMWARE / NAME
        self.netlink = None

    def __enter__(self) -> "Radio":
        need_root()
        found = problems(interface(), self.kind, self.alone)
        if found:
            raise WifiError("; ".join(found))
        return self

    def _take(self) -> None:
        ifname = interface()
        # NetworkManager must not touch the interface: a Wi-Fi scan transmits.
        if run("systemctl", "is-active", "NetworkManager", check=False).strip() == "active":
            NM_CONF.parent.mkdir(parents=True, exist_ok=True)
            NM_CONF.write_text("[keyfile]\nunmanaged-devices=driver:brcmfmac;interface-name:" + ifname + "\n")
            run("nmcli", "general", "reload")
            for _ in range(20):
                if "unmanaged" in run("nmcli", "-g", "GENERAL.STATE", "device", "show", ifname, check=False):
                    break
                time.sleep(0.25)
            else:
                raise WifiError(f"NetworkManager does not let go of {ifname}")
        self.taken = True

    def load(self, image: bytes) -> driver.Chip:
        """Starts the chip with this firmware."""
        if self.taken:
            self.say("loading the receive firmware again")
        else:
            self._take()
            self.say("loading the receive firmware (Wi-Fi is off from now on)")
        (self.dir / "brcm").mkdir(parents=True, exist_ok=True)
        (self.dir / f"brcm/{self.kind.file}.bin").write_bytes(image)
        for kind in ("txt", "clm_blob"):
            if radio_file(kind, self.kind):
                shutil.copyfile(radio_file(kind, self.kind), self.dir / f"brcm/{self.kind.file}.{kind}")
        self._close()
        unload()
        run("modprobe", "brcmfmac", f"alternative_fw_path={NAME}")
        ifname = self._wait_interface()
        self.netlink = driver.Netlink()
        self.chip = driver.Chip(int((NET / ifname / "ifindex").read_text()), self.netlink)
        version = self.chip.version()
        if "WLTEST" not in version:
            raise WifiError(f"the chip runs another firmware: {version}")
        # Before the interface goes up: scans, should any come, only listen.
        self.chip.command(driver.WLC_SET_PASSIVE_SCAN, 1)
        run("ip", "link", "set", ifname, "up")
        self.chip.set("mpc", 0)     # do not switch the radio off when idle
        self.chip.command(driver.WLC_UP, 0)
        time.sleep(0.2)
        # Receive only. The firmware plays test tones when it starts the radio and in a periodic calibration, but not on
        # a channel change or a capture (followed through its code). So: start on channel 1, whose frequency is the
        # normal one, and stop the periodic part before the first foreign frequency.
        self._first_channel()
        self.chip.set("phy_watchdog", 0)
        return self.chip

    def _close(self) -> None:
        if self.netlink:
            self.netlink.close()
            self.netlink = None

    def _first_channel(self) -> None:
        """Channel 1, under a country setting that allows it: XZ is the vendor's one for the world."""
        said = []
        for country in ("XZ", "US") if self.kind.needs_clm else ("XZ", "US", ""):
            try:
                if country:
                    self.chip.set_country(country)
                self.chip.command(driver.WLC_UP, 0)
                time.sleep(0.2)
                self.chip.tune(1)
                return
            except driver.DriverError as e:
                said.append(f"{country}: {e}")
        raise WifiError("no channel to start on. " + "; ".join(said) + kernel_log())

    def _wait_interface(self) -> str:
        for _ in range(60):
            name = interface()
            if name:
                return name
            time.sleep(0.25)
        raise WifiError("the Wi-Fi chip did not start" + kernel_log())

    def __exit__(self, *_exc) -> None:
        self._close()
        try:
            restore(self.say)
        except WifiError as e:
            self.say(f"the normal Wi-Fi did not come back: {str(e).splitlines()[0]}\na reboot restores it")


def restore(say=print) -> None:
    """The normal firmware and settings again; also after a crash."""
    need_root()
    if scanner_loaded() or interface() is None:
        say("restoring the normal Wi-Fi")
        unload()
        run("modprobe", "brcmfmac")
        for _ in range(60):
            if interface():
                break
            time.sleep(0.25)
        else:
            raise WifiError("no Wi-Fi interface after 15 s" + kernel_log())
    shutil.rmtree(FIRMWARE / NAME, ignore_errors=True)
    if NM_CONF.exists():
        NM_CONF.unlink()
        run("nmcli", "general", "reload")
