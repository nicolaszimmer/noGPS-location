# The Pi 5

Its Wi-Fi chip is the BCM43455. The [first page](../README.md) says what you need and how to begin.

## What a scan shows

You get frequency, cell number (PCI), FDD or TDD, width and antenna ports, and from the cell's system information (SIB1):

- **operator**: the name for the networks of Germany, Austria and Switzerland, else the code, such as `208-01`
- **area**: the tracking area code
- **cell**: number of the base station and of the cell on it

This second part takes a few seconds more per frequency. `--no-names` leaves it out. A `-` means that the message was not
readable; more recordings help with weak cells: `--long-snapshots 600`. `no SIB1`: the cell was heard well a dozen times where
the message should have been, but there was none. Another time there may be one.

**The cells also name their neighbours.** Phones need to know where else to listen, so a cell lists the operator's other LTE carriers
(SIB5) and sometimes other cells on its own (SIB4). `sudo ./pi5-lte-scan scan --neighbours` reads those lists, too. They tell
frequencies far outside this chip's reach, and nothing is concluded from the frequency heard. Most lists name carriers
without cell numbers, and none contains a place. This takes up to a minute more per frequency; `--neighbours 120` allows two.

**Nothing found?** Keep the captures: `sudo ./pi5-lte-scan scan --keep captures`. The folder can be searched again
on any Linux computer (`./pi5-lte-scan analyse captures`), and `./pi5-lte-scan inspect captures` shows whether they hold any
LTE signal at all. Its output tells nothing about the place.

## What it does to your Pi

For the scan it loads other firmware into the Wi-Fi chip's memory, then loads the normal one again: at the end, after an
error and after Ctrl-C. Nothing survives a reboot. Should the Wi-Fi stay away: `sudo ./pi5-lte-scan restore`, or reboot.
Before it exchanges the driver it waits until `wpa_supplicant` has let go of the chip: many kernels crash otherwise
([CVE-2026-99061](https://www.cve.org/CVERecord?id=CVE-2026-99061), fixed in 6.12.113 and 6.18.57). Keep the Pi up to date.
It refuses to start if your SSH session runs over the Wi-Fi, or if the Wi-Fi is the only way to the internet.

**Transmitting:** the scanner never asks the chip to transmit, and keeps NetworkManager away from it (a Wi-Fi scan
would transmit). The firmware plays short test tones when it starts the radio and in a periodic calibration. The scanner
starts the radio on the normal Wi-Fi channel 1 and stops the periodic part before it tunes elsewhere. In the firmware's
code, no direct call leads from a channel change or a capture to the test tones. This is read from the code, not measured.

## How it works

1. **Tuning.** The firmware has a table of synthesizer settings for each Wi-Fi channel. `pi5scan/fwpatch.py` computes new
   rows for channels 2 to 11. The formulas reproduce all 59 original rows exactly.
2. **Capture.** The manufacturing firmware can record 16,000 raw samples (0.8 ms). Its own table of channels allowed by country is
   empty, so it gets the Pi's, and the country `XZ` (world). `pi5scan/driver.py` fetches 150 such snapshots
   per tuning through the stock Wi-Fi driver.
3. **Sample rate.** 20.02 MS/s above the normal Wi-Fi frequencies, as measured with real cells. RPIThread found the same odd
   factor, 961/960, in this chip's sample clock. Below them (bands 30 and 40) it is about 5 %
   lower according to pi5-wifi-sdr's measurements. If no cell turns up, the search tries the other rate, too.
4. **Search.** NoModem's cell search (`dsp/pss.c`, `dsp/sss.c`, unchanged) looks at every 100 kHz step. An LTE cell sends
   its sync signals every 5 ms, so about one snapshot in eight has them.
5. **Settings.** `dsp/mib.c` decodes the cell's MIB. The checksum in it also confirms the cell.

6. **Operator.** The message with it takes 1 ms and comes every 20 ms. The firmware is loaded once more, tuned to the
   exact frequencies of the cells found, with two instructions changed: the buffer then holds 40,960 samples. Of 200
   recordings of 2 ms, about ten have the whole message. Cells that stay unreadable get a second try on another channel. `dsp/sib.c` decodes it, and adds up several if one is too weak. It
   first measures the exact frequency and sample rate from the recordings.

7. **Neighbours** (`--neighbours`). SIB1 comes at a fixed time, the messages with the lists do not: SIB1 only has their timetable, for
   each a window of up to 40 ms every 80 ms to 5 s. In which milliseconds of it a cell sends, it does not tell. Recordings at random
   would see 3 % of the time. So `pi5scan/neighbours.py` aims: the MIBs in the recordings of step 6 have the frames' numbers,
   which gives the windows on the Pi's clock, and each recording goes to another millisecond of a window. Where a recording really
   began is read from the cell's pilots, which differ in every subframe; the whole width of the cell decides. `dsp/si.c` reads SIB2 to
   SIB5, as the blocks in a message can only be told apart by reading them in order.

In 27 simulated scenes every cell with at least 0 dB signal-to-noise was found (23 of 23), 4 of the 16 weaker ones, and
none that was not there. The operator was read in all of 31 simulated setups (all widths, 1, 2 and 4 ports, FDD and TDD),
and in ten recordings down to about -5 dB. The lists of neighbours were read in all of 30 such setups, by signals from srsRAN with messages
encoded by [pycrate](https://github.com/pycrate-org/pycrate); of 7,600 random messages, `dsp/si.c` and `dsp/sib1.c` read every
one without an error. With a real Pi 5 both lists of
one cell were read: SIB5 with seven carriers in five bands, the same in two scans, and SIB4 with one other cell on its own carrier. In the
second scan the recordings began within 0.04 ms of where they were aimed. Another strong cell comes and goes within minutes, and at
times it sends only pilots, sync signals and its MIB: in one recording none of 78 clearly received subframes had a control message for
anyone, while the same check found some in 50 of 191 subframes of an ordinary cell; and 1,500 records of a Zero 2 W added up showed no SIB1
either. One and a half hours later the same cell did send its SIB1, and it was read.
