# SPDX-License-Identifier: AGPL-3.0-or-later
"""Taking the Wi-Fi over and giving it back, with the system's commands recorded instead of run."""

import contextlib
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from pi5scan import driver, wifi


@contextlib.contextmanager
def loaded(say):
    with wifi.Radio(say) as radio:
        radio.load(b"image")
        yield radio


class System:
    def __init__(self, tmp: Path, version="7.120.5.1 (C0 WLTEST)", nm=True, p2p_polls=3, crash=False):
        self.log, self.version, self.nm, self.loaded = [], version, nm, "normal"
        self.p2p_polls, self.crash = p2p_polls, crash     # so often wpa_supplicant's P2P device is still seen
        self.tmp = tmp
        (tmp / "net/wlan0").mkdir(parents=True)
        (tmp / "net/wlan0/ifindex").write_text("3\n")
        (tmp / "pi.txt").write_text("boardrev=1")
        (tmp / "pi.clm_blob").write_text("countries")
        self.country, self.countries = "", ("XZ", "US")
        system = self

        class Chip(driver.Chip):
            def dcmd(self, cmd, data, size, set_):
                system.log.append(("chip", cmd, data.split(b"\0")[0].decode() if cmd in (262, 263) else data))
                # As on a real Pi: without the country file and a country in it, no channel is allowed
                if data.startswith(b"country\0"):
                    system.country = data[16:18].decode()
                if data.startswith(b"chanspec\0") and set_ and system.country not in system.countries:
                    raise driver.DriverError("the firmware refused to set 'chanspec': Bad Channel")
                if data.startswith(b"chanspec\0") and not set_:
                    return b"\x01\x10\0\0"      # channel 1
                return system.version.encode() + b"\0"
        self.patches = [
            mock.patch.object(wifi, "run", self.run), mock.patch.object(wifi, "NET", tmp / "net"),
            mock.patch.object(wifi, "FIRMWARE", tmp / "firmware"), mock.patch.object(wifi, "NM_CONF", tmp / "nm/90.conf"),
            mock.patch.object(wifi, "problems", lambda *_: []), mock.patch.object(wifi, "radio_file", lambda kind, chip: tmp / f"pi.{kind}"),
            mock.patch.object(wifi, "interface", lambda: "wlan0" if self.loaded in ("normal", "scanner") else None),
            mock.patch.object(wifi, "modules", lambda: ["brcmfmac_wcc", "brcmfmac"] if self.loaded else []),
            mock.patch.object(wifi.time, "sleep", lambda _: None), mock.patch.object(wifi.os, "geteuid", lambda: 0),
            mock.patch.object(wifi, "p2p_device_exists", self.p2p), mock.patch.object(wifi, "scanner_loaded", lambda: self.loaded == "scanner"),
            mock.patch.object(driver, "Netlink", mock.Mock), mock.patch.object(driver, "Chip", Chip)]

    @staticmethod
    def refuse():
        raise driver.DriverError("the firmware refused to set 'chanspec': Bad Channel")

    def p2p(self, _ifname):
        self.log.append(("p2p?",))
        self.p2p_polls -= 1
        return self.loaded == "normal" and self.p2p_polls >= 0

    def run(self, *cmd, check=True):
        self.log.append(cmd)
        if cmd[:2] == ("modprobe", "-r"):
            # CVE-2026-99061: the kernel crashes if wpa_supplicant's P2P device is still there
            assert self.loaded != "normal" or self.p2p_polls < 0, "driver removed under wpa_supplicant"
            if self.crash:      # as seen on a Pi: the interface is gone, the modules are still there
                self.loaded = "stuck"
                raise wifi.WifiError("'modprobe -r brcmfmac_cyw' failed: Module brcmfmac_cyw is in use")
            self.loaded = ""
        elif cmd[0] == "dmesg":
            return "[1.0] usb 1-1: new device\n[2.0] Internal error: Oops: 96000044 [#1]\n[2.1] pc : _cfg80211_unregister_wdev+0x6c\n"
        elif cmd[0] == "modprobe":
            self.loaded = "scanner" if len(cmd) > 2 else "normal"
            if self.loaded == "scanner":
                assert next((self.tmp / "firmware/pi5-lte-scan/brcm").glob("brcmfmac434??-sdio.bin")).read_bytes().startswith(b"image")
                assert next((self.tmp / "firmware/pi5-lte-scan/brcm").glob("brcmfmac434??-sdio.txt")).read_text() == "boardrev=1"
                if not next((self.tmp / "firmware/pi5-lte-scan/brcm").glob("brcmfmac434??-sdio.clm_blob")).exists():
                    self.countries = ()
                assert not self.nm or "wlan0" in (self.tmp / "nm/90.conf").read_text()
        elif cmd[0] == "systemctl":
            return "active\n" if self.nm else "inactive\n"
        elif "GENERAL.STATE" in cmd:
            return "10 (unmanaged)\n"
        return ""

    def __enter__(self):
        for p in self.patches:
            p.start()
        return self

    def __exit__(self, *_):
        for p in self.patches:
            p.stop()

    def is_normal(self):
        return self.loaded == "normal" and not (self.tmp / "firmware/pi5-lte-scan").exists() and not (self.tmp / "nm/90.conf").exists()


class TakeOver(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.tmp = Path(tmp.name)

    def test_order_and_way_back(self):
        with System(self.tmp) as s:
            with loaded(lambda *_: None):
                self.assertEqual(s.loaded, "scanner")
            self.assertTrue(s.is_normal())
        # NetworkManager lets go before the firmware loads; scans are passive before the interface goes up; the radio
        # starts on the normal channel 1, then the periodic calibration stops.
        at = {k: next(i for i, e in enumerate(s.log) if e[:len(k)] == k) for k in (
            ("nmcli", "general", "reload"), ("modprobe", "brcmfmac", "alternative_fw_path=pi5-lte-scan"),
            ("chip", driver.WLC_SET_PASSIVE_SCAN), ("ip", "link", "set", "wlan0", "up"), ("chip", driver.WLC_UP),
            ("chip", driver.WLC_SET_VAR, "chanspec"), ("chip", driver.WLC_SET_VAR, "phy_watchdog"))}
        self.assertEqual(list(at.values()), sorted(at.values()))

    def test_comes_back_after_an_error_or_ctrl_c(self):
        for error in (ValueError, KeyboardInterrupt, SystemExit):
            with self.subTest(error=error), tempfile.TemporaryDirectory() as tmp, System(Path(tmp)) as s:
                with self.assertRaises(error), loaded(lambda *_: None):
                    raise error
                self.assertTrue(s.is_normal())

    def test_second_firmware(self):
        """Another firmware without the normal Wi-Fi in between, with all precautions again."""
        said = []
        with System(self.tmp) as s:
            with loaded(said.append) as radio:
                before = len(s.log)
                radio.load(b"image 2")
                self.assertEqual((s.tmp / "firmware/pi5-lte-scan/brcm/brcmfmac43455-sdio.bin").read_bytes(), b"image 2")
                again = s.log[before:]
                self.assertNotIn(("nmcli", "general", "reload"), again)
                self.assertNotIn(("modprobe", "brcmfmac"), again)
                self.assertEqual([e[2] for e in again if e[:2] == ("chip", driver.WLC_SET_VAR)], ["mpc", "country", "chanspec", "phy_watchdog"])
                self.assertIn(("chip", driver.WLC_SET_PASSIVE_SCAN, b"\1\0\0\0"), again)
            self.assertTrue(s.is_normal())
        self.assertEqual(said, ["loading the receive firmware (Wi-Fi is off from now on)", "loading the receive firmware again",
                                "restoring the normal Wi-Fi"])

    def test_small_chip(self):
        """Its own file names; and if no country setting is accepted, the firmware's own is tried."""
        with System(self.tmp) as s:
            with wifi.Radio(lambda *_: None, wifi.SMALL, alone=True) as radio:
                radio.load(b"image")
                names = sorted(p.name for p in (s.tmp / "firmware/pi5-lte-scan/brcm").iterdir())
            self.assertEqual(names, [f"brcmfmac43430-sdio.{kind}" for kind in ("bin", "clm_blob", "txt")])
            self.assertTrue(s.is_normal())
        with tempfile.TemporaryDirectory() as tmp, System(Path(tmp)) as s:
            s.countries = ()
            tried = []
            with mock.patch.object(driver.Chip, "tune", lambda _self, channel: tried.append(s.country) or (len(tried) < 3 and s.refuse())):
                with wifi.Radio(lambda *_: None, wifi.SMALL, alone=True) as radio:
                    radio.load(b"image")
            self.assertEqual(tried, ["XZ", "US", "US"])     # the third time without another country

    def test_country(self):
        with System(self.tmp) as s, loaded(lambda *_: None):
            self.assertEqual(s.country, "XZ")
        with tempfile.TemporaryDirectory() as tmp, System(Path(tmp)) as s:
            s.countries = ("US",)
            with loaded(lambda *_: None):
                self.assertEqual(s.country, "US")

    def test_no_country_works(self):
        with System(self.tmp) as s:
            s.countries = ()
            with self.assertRaisesRegex(wifi.WifiError, "XZ: .*Bad Channel; US: .*Bad Channel"), loaded(lambda *_: None):
                self.fail("must not get here")
            self.assertTrue(s.is_normal())

    def test_waits_for_wpa_supplicant(self):
        with System(self.tmp, p2p_polls=9) as s, loaded(lambda *_: None):
            down, out = s.log.index(("ip", "link", "set", "wlan0", "down")), s.log.index(("modprobe", "-r", "brcmfmac_wcc"))
            self.assertEqual(s.log[:down].count(("p2p?",)), 10)
            self.assertLess(down, out)

    def test_gives_up_if_wpa_supplicant_stays(self):
        """Then the driver is not touched at all, neither on the way back."""
        with System(self.tmp, p2p_polls=10**6) as s:
            with self.assertRaisesRegex(wifi.WifiError, "wpa_supplicant"), loaded(lambda *_: None):
                self.fail("must not get here")
            self.assertFalse([e for e in s.log if e[0] == "modprobe"])
            self.assertTrue(s.is_normal())

    def test_driver_stuck_in_the_kernel(self):
        """Says what the kernel said, once, and that only a reboot helps; does not wait for an interface in vain."""
        said = []
        with System(self.tmp, crash=True) as s:
            with self.assertRaises(wifi.WifiError) as e, loaded(said.append):
                self.fail("must not get here")
            self.assertFalse([x for x in s.log if x[:2] == ("modprobe", "brcmfmac")])
        self.assertIn("Module brcmfmac_cyw is in use", str(e.exception))
        self.assertIn("_cfg80211_unregister_wdev", str(e.exception))
        self.assertNotIn("usb 1-1", str(e.exception))
        self.assertIn("reboot", "\n".join(said))

    def test_restore_leaves_a_normal_driver_alone(self):
        with System(self.tmp) as s:
            (self.tmp / "nm").mkdir()
            (self.tmp / "nm/90.conf").write_text("left over")
            wifi.restore(lambda *_: None)
            self.assertFalse([e for e in s.log if e[0] == "modprobe"])
            self.assertTrue(s.is_normal())

    def test_comes_back_if_the_firmware_is_not_the_right_one(self):
        with System(self.tmp, version="7.45.265 (normal)", nm=False) as s:
            with self.assertRaisesRegex(wifi.WifiError, "another firmware"), loaded(lambda *_: None):
                self.fail("must not get here")
            self.assertTrue(s.is_normal())

    def test_does_not_start_without_root(self):
        with System(self.tmp) as s, mock.patch.object(wifi.os, "geteuid", lambda: 1000):
            with self.assertRaisesRegex(wifi.WifiError, "needs root"), loaded(lambda *_: None):
                self.fail("must not get here")
            self.assertEqual(s.log, [])


WIFI_ROUTE = "default via 192.0.2.1 dev wlan0 proto dhcp src 192.0.2.7 metric 600 \n"
CABLE_ROUTE = "default via 192.0.2.1 dev eth0 proto dhcp src 192.0.2.8 metric 100 \n"


class UsersConnection(unittest.TestCase):
    """Is the user about to be cut off? The Wi-Fi has 192.0.2.7, the cable 192.0.2.8."""

    def problems(self, routes, routes6="", ssh=""):
        def run(*cmd, **_):
            if "route" in cmd:
                return routes6 if "-6" in cmd else routes
            return ("3: wlan0    inet 192.0.2.7/24 brd 192.0.2.255 scope global wlan0\n"
                    "3: wlan0    inet6 fe80::7/64 scope link \n")
        with mock.patch.object(wifi, "run", run), mock.patch.object(wifi, "model", lambda: "Raspberry Pi 5 Model B Rev 1.1"), \
                mock.patch.dict("os.environ", {"SSH_CONNECTION": ssh}):
            return "\n".join(p for p in wifi.problems("wlan0") if "runs over" in p or "root" in p)

    def test_internet_only_over_wifi(self):
        self.assertIn("internet connection runs over wlan0 alone", self.problems(WIFI_ROUTE))
        self.assertIn("internet connection runs over wlan0 alone", self.problems("", "default via fe80::1 dev wlan0 proto ra metric 600 \n"))

    def test_cable_and_wifi_together(self):
        """Both connected, whichever comes first: the cable carries on alone."""
        self.assertEqual(self.problems(CABLE_ROUTE + WIFI_ROUTE), "")
        self.assertEqual(self.problems(WIFI_ROUTE + CABLE_ROUTE), "")
        self.assertEqual(self.problems(CABLE_ROUTE), "")
        self.assertEqual(self.problems(CABLE_ROUTE, "default via fe80::1 dev wlan0 proto ra metric 600 \n"), "")

    def test_unplugged_cable_does_not_count(self):
        self.assertIn("internet connection", self.problems(CABLE_ROUTE.replace("metric 100", "metric 100 linkdown") + WIFI_ROUTE))

    def test_ssh(self):
        both = CABLE_ROUTE + WIFI_ROUTE
        self.assertIn("SSH session runs over wlan0", self.problems(both, ssh="192.0.2.9 50000 192.0.2.7 22"))
        self.assertIn("SSH session runs over wlan0", self.problems(both, ssh="fe80::9%wlan0 50000 fe80::7%wlan0 22"))
        self.assertEqual(self.problems(both, ssh="192.0.2.9 50000 192.0.2.8 22"), "")

    def test_ssh_is_seen_through_sudo(self):
        """sudo takes SSH_CONNECTION out of the environment; the shell above still has it."""
        code = "from pi5scan import wifi; print(wifi.ssh_address())"
        root = str(Path(wifi.__file__).resolve().parent.parent)
        out = subprocess.run(["sh", "-c", 'env -u SSH_CONNECTION "$0" -B -c "$1"; exit $?', sys.executable, code], cwd=root,
                             env={**os.environ, "PYTHONPATH": root, "SSH_CONNECTION": "192.0.2.9 50000 192.0.2.7 22"},
                             capture_output=True, text=True, check=False)
        self.assertEqual(out.stdout.strip(), "192.0.2.7", out.stderr)


if __name__ == "__main__":
    unittest.main()
