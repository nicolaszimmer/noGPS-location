# noGPS-location

**Where have I been, without GPS?** A Raspberry Pi Pico W can tell with nothing but the Wi-Fi chip that it already has. It listens to what the LTE cells around it broadcast to everyone, and notes which cells they are.
From the places of their base stations a computer then works out the way. No GPS, no modem, no SIM, no SDR stick. A Pi 5 hears the cells, too, and
works out its position itself, offline. A Zero 2 W reads them so far.

<img src="docs/img/picos.jpg" width="420" alt="Two Raspberry Pi Pico W seen from above: the left one sits on a black board with a battery and a switch, the right one is bare, with a sheet of acrylic on top">

*Left: the Pico that was carried on the walks below, on its battery board. Right: another one. Nothing is added for the reception; the antenna is the one on the board.*

A research project. [NoModem](https://github.com/jonathanmuller/nomodem) has shown that a Wi-Fi chip can receive LTE. This one shows that the idea carries over to other chips, down to a
microcontroller for a few euros that does all of the listening by itself, and what a position made of that is worth.

## Two walks

In December 2026 a Pico W was carried along in a bag, on its battery, and observed the cells once a minute or as often as it could. GPS recorded the true way meanwhile. The [server](server/README.md) of this repository made
positions of the Pico's log, with the base stations in `cells/`, and drew these maps.

| First walk: 6.4 km | Second walk: 4 km |
|---|---|
| ![The way by GPS, a long loop, and the way by the cells, which has the same direction and length but runs up to 700 m beside it](docs/img/walk-1.png) | ![The way by GPS, an open ring, and the way by the cells, which follows it some 200 m further inside](docs/img/walk-2.png) |
| half of the positions within **320 m**, 90 % within 660 m | half within **180 m**, 90 % within 280 m |

*Orange: GPS. Blue dots: the positions by the cells. Blue line: the way that follows from them. Grey: how far off each one is. Both pictures have the same scale; the begin and the end of the ways are left out. The numbers
are for all of each walk.* How this was measured, and what one can conclude from two walks: [research](research/README.md#on-foot).

## What a scan looks like

```
$ sudo ./pi5-lte-scan scan --band 7
    MHz band EARFCN  PCI type width   ports signal   SNR seen  operator      area       cell
 2630.0    7   2850   87 FDD  10 MHz  2       28.0   6.4   21  Vodafone     65000  703710/2
 2650.0    7   3050  397 FDD  20 MHz  4       28.1   5.4   15  Telekom        101   74565/1
```
(made-up cells, to show the format)

## What works, and what does not yet

Measured in December 2026, in one city, on one or two boards of each kind.

| | Pi 5 | Zero 2 W | Pico W |
|---|---|---|---|
| Wi-Fi chip | BCM43455 | BCM43430A1 | CYW43439 |
| One recording | 0.8 to 2 ms | 0.4 ms | 0.4 ms |
| Finds cells | yes | yes | yes, by itself |
| Reads operator, area and cell identity | yes | yes, minutes for each cell | yes, by itself, a strong cell in some 6 seconds |
| Works without a computer, on a battery | no | no | yes, and has room for two months of observations |
| More | [docs/pi5.md](docs/pi5.md) | [docs/zero-2w.md](docs/zero-2w.md) | [docs/pico-w.md](docs/pico-w.md) |

- **The identity always comes from the cell's own message,** with its checksum. Nothing is concluded from the frequency or from a cell's number, and what cannot be read is not shown.
- **Only band 7** (2620 to 2690 MHz) has been tried with real cells. The Pi 5's chip can be tuned from some 2220 to 3001 MHz, so bands 30, 38, 40 and 41 may work, too; the last three send and receive in turns (TDD), which its search knows, but has only seen in computed signals. A Pico W's can be tuned [from 2323 to 2884 MHz](docs/pico-w.md#how-far-can-it-be-tuned), but its program does not know TDD, which leaves band 30. The usual bands below 2 GHz are out of reach. Band 7 is
  common in European cities and rare outside of them; the US does not use it.
- **The position is a district, not a street:** see the [walks](#two-walks). In other people's drives through Vienna half of the estimates are within some 300 m, too ([below](#position-without-gps)).
- **Not tried yet:** the Pico's own upload over Wi-Fi, which is written and tested in parts.
- **How the positions were made and measured,** and what did not help, is in [`research/`](research/README.md).

## Try it on a Pi 5

You need Raspberry Pi OS (Bookworm or later) and **Ethernet**, or a screen and keyboard: the Wi-Fi is off during a scan and comes back afterwards.

```sh
sudo apt install build-essential git
git clone https://github.com/nicolaszimmer/noGPS-location && cd noGPS-location
./pi5-lte-scan selftest             # does the search work on this computer? no radio, no root
./pi5-lte-scan firmware             # download the receive firmware (0.5 MB, checksum checked)
./pi5-lte-scan check                # is this Pi ready? changes nothing
sudo ./pi5-lte-scan scan            # band 7; or: --band 7,38
```

The program for all boards is called `pi5-lte-scan`, as it began on a Pi 5. What the columns mean, more options, and what to do if nothing is found: [docs/pi5.md](docs/pi5.md). For the other boards see [the Zero 2 W](docs/zero-2w.md) and [the Pico W](docs/pico-w.md).

## Position without GPS

```sh
sudo ./pi5-lte-scan scan --locate                        # position and a map link
sudo ./pi5-lte-scan scan --at 48.2082,16.3738            # you know where you are: how far off is the estimate?
```

The scanner looks up the base stations it hears in a file with every station of the country (`cells/`: Germany, Austria, Switzerland, United Kingdom, United States;
[others](research/README.md#other-countries)). Nothing is sent anywhere. `--at` hides the position and the cells' identities, so its output can be shown to others.

How good is it? Measured with this code on other people's drive tests, using only what a Pi can hear (band 7):

| | Half of the positions within | 68 % within | 90 % within |
|---|---|---|---|
| Vienna, scanner, 5792 places | 320 m | 520 m | 1840 m |
| Vienna, 3 or more stations heard | 270 m | 360 m | 720 m |
| Edinburgh, phone, one station at a time | 710 m | 1080 m | 2190 m |

A [server of your own](server/README.md) shows the Pico's log on a map. It also uses cells that were only heard, and the differences of their times. For a real Pico W at one known
place, 1400 observations of three days: half within 250 m, 90 % within 330 m, the farthest 1.6 km off. In the US only bands 30 and 41 are in the chips' reach, and the accuracy there has not been measured.
[How it works, how it was measured, and what did not help](research/README.md)

## Other uses

If the place is known and stays the same, the log is worth something, too: a Pico W on a power supply, or several of them, that write down for months which cells there are.

**Watching LTE over a long time, for research.** Each observation has the carrier, number, strength and relative time of every cell heard, and operator, area and identity of those that could be read. The Pico's memory has room
for two months of one every five minutes, and with a [server of your own](server/README.md) there is no end to it. Questions that this can help with: which cells and carriers are added, moved, renumbered or switched off, for
example at night? How often does one fail? Do the stations of a network stay in step? How old is the public data on cells? The large open collection, Mozilla's, has ended in 2024.

**Noticing what does not belong there, possibly an IMSI catcher.** Such a device pretends to be a cell of a real operator, so that phones tell it who they are. Who knows what is normal at a place can see what is not:

- a strong cell that was never heard before, and is gone after some minutes or hours
- an identity that is in no database, or whose station should be many kilometres away
- another area code than the same operator's cells around it: that makes phones report to it
- the number and carrier of a known cell, but another identity
- a cell that names no neighbours (only the Pi 5 reads that so far)

The devices record all of this, but **a detector has not been built, and nothing here has been tried with a real IMSI catcher.** And there are limits that no program removes:

- **It hears band 7 only.** A catcher on another band, or with 2G, 3G or 5G, goes unnoticed. That nothing was found does not mean that nothing was there.
- **It hears only what is broadcast.** The surest sign, a cell that asks phones for their identity, is in messages to the single phone. [Rayhunter](https://www.eff.org/deeplinks/2025/03/meet-rayhunter-new-open-source-tool-eff-detect-cellular-spying)
  watches for those, on a mobile hotspot.
- **A good copy of a real cell looks like that cell.**
- **Most of what is unusual is harmless:** a new station, a mobile one at an event, old data. So what is found is a reason to look closer, and never a proof.

Others have gone this way with other hardware: [fixed receivers](https://eprints.cs.univie.ac.at/6489/1/DabrowskiEtAl-IMSI-Catcher-Catcher-ACSAC2014.pdf) (2014), [sensors in cars](https://seaglass.cs.washington.edu) all over two cities (2017), and
[measurements](https://cise.ufl.edu/~butler/pubs/ndss25-tucker-marlin.pdf) of how often real networks ask phones for their identity (2025).

## Before you use it

- **It only listens.** The scanner never asks the chip to transmit, and it is built so that the firmware does not play its short test tones while it is tuned to LTE. (When it starts, the Pi 5's plays some on a normal
  Wi-Fi channel.) This is read from the firmware's code and partly tested in an emulator, not measured with a spectrum analyser. The Pico transmits on Wi-Fi only if you have set up its upload.
- **It reads what cells tell everyone:** which cell this is, which neighbours it has. No calls, no messages, nothing about any phone.
- **Whether receiving that is allowed** depends on your country. In most it is; check yours.
- **A list of cells is as good as an address.** Public databases have their coordinates. Remove area and cell before you share a result, and do not share captures.
- **Nothing on the Pi is changed for good.** The other firmware is in the Wi-Fi chip's memory only; the normal one comes back after the scan, and at the latest with a reboot ([details](docs/pi5.md#what-it-does-to-your-pi)).
  On a Pico, of course, the program replaces the one that was there.
- **The chips' firmware is not in this repository,** and is not to be passed on with it. The programs download it from where it is published, and change a few places of it on their way into the chip's
  memory. Infineon's licence for that of the Zero 2 W and the Pico W does not allow changes, nor reverse engineering beyond what the law permits. What the law permits differs from country to country,
  so that is for you to judge.

## How it works

The chips' manufacturing firmware can record raw samples, for tests in the factory. New rows in its table of channels tune the synthesizer to LTE, and small pieces of new code record at a given microsecond.
Such a recording is shorter than an LTE message. But a cell repeats itself, so many recordings are laid on top of each other, each in its place, until the message's checksum is right. On the way the program has
to find the cell's timing, the crystal's error and the frame's number, from signals that are often weaker than the noise. All of it is plain C and Python.

## Tests

```sh
make -j4 test       # some minutes; the emulator tests need 'pip install unicorn', and the chips' firmware
```

The decoder is tested with simulated signals and with those of two independent programs, srsRAN and NoModem. The code for the chips runs in an emulator, together with the real firmware. A real board has
nevertheless shown something new each time, so the pages tell which statement comes from where: *in simulation*, *on a real Pico W*, *read from the code*.

What is planned: [ROADMAP.md](ROADMAP.md).

## Credits and licence

GNU AGPL-3.0-or-later ([LICENSE](LICENSE)).

- [NoModem](https://github.com/jonathanmuller/nomodem) (AGPL-3.0): the idea, and `pss.c`, `sss.c`, `sib1.c`,
  `cell_search.h`; the layout of the control region
- [srsRAN 4G](https://github.com/srsran/srsRAN_4G) (AGPL-3.0): the tables of block sizes and of the turbo code's
  interleaver, and the signals in `tests/data`
- [pycrate](https://github.com/pycrate-org/pycrate): encoded the messages the tests read, from 3GPP's own definition
- [pi5-wifi-sdr](https://github.com/TheOddSock/pi5-wifi-sdr): discovered and documented the capture and the tuning on the
  Pi 5. No code of it is used here
- [RPIThread](https://github.com/Exerra/RPIThread): measurements of the same chip, among them which part of its sample memory
  the MAC writes to
- Mozilla Location Service: the positions in `cells/`, from its [last export](https://archive.org/details/MLS_Full_Cell_Export_Final)
  (public domain)
- [Infineon](https://github.com/Infineon/whd-expansion): publishes the small chip's manufacturing firmware. It is downloaded from
  there and is not part of this project. [Its licence](https://github.com/Infineon/whd-expansion/blob/0f13160971d02e7b1d4bd569da0d5eb96f2692d9/LICENSE.txt) allows neither changes nor, beyond what the law
  permits, reverse engineering
- [Nexmon](https://github.com/seemoo-lab/nexmon): hosts the manufacturing firmware. It is Broadcom's, is not part of
  this project and is not to be passed on with it
