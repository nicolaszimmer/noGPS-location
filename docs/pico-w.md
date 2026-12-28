# The Pico W

Its Wi-Fi chip, the CYW43439, is a relative of the Zero's, with other firmware. A real Pico W found a 20 MHz cell and read its message:
operator, area and identity. So far the Pico only passes the chip's data on. A computer on its USB port, here a Pi 5, controls the chip and
does all the computing.

```sh
cmake -S pico -B build/pico && make -C build/pico       # needs cmake, gcc-arm-none-eabi, libnewlib-arm-none-eabi
picotool load -f -x build/pico/lte_bridge.elf           # replaces the program on the Pico
./pi5-lte-scan probe ~/pico --pico                      # then as above, always with --pico for a recording; the computer keeps its network
./pi5-lte-scan probe ~/pico-cell --pico --cells 2650000:397
```

It is slow: a recording takes 0.16 s to get through the chip's packets, and the message of one cell 12 to 13 minutes, search included.
None of 3472 recordings came too late in one run, one in twenty in another with other work on the computer. Those are left out.

**Transmitting:** in this firmware, too, every way to a test tone that could be found leads through two places. The patch
(`pi5scan/cyw43439.py`) blocks both, on every channel. This is read from the code, not measured.

A cell's SIB1 may be missing, and the report says so. One board read operator, area and identity of a cell. Another one, elsewhere in the
same home, heard the same cell number on the same frequency at the same time: a clear MIB, but nothing that repeats where the SIB1 belongs.
Why is not known yet. They may be two cells with one number.

## How far can it be tuned?

The Wi-Fi channels end at 2484 MHz, the cells of band 7 begin at 2620. What lies beyond can be found out without laboratory equipment and without sending:

```sh
./pi5-lte-scan sweep                                    # 2000 to 3200 MHz; with --from, --to and --keep FILE. Needs lte_bridge on the Pico
```

The ruler is the chip's own crystal: it can be heard faintly at each multiple of its 37.4 MHz. Tuned to 4.7 MHz below or above one, it has to show up there. How weak a signal may be at each frequency this does
not tell: that takes a source of known strength.

**One Pico W, measured twice** (December 2026): **it can be tuned from 2323 to 2884 MHz.**

| MHz | asked | in its place | |
|---|---|---|---|
| 2015 to 2314 | 17 | 3 | No multiple from both sides, and none of the three in the first run: chance |
| 2323 to 2464 | 8 | 8 | Within 7.3 kHz. At seven of them the chip took samples at another rate, which is only measured, so this is rougher |
| 2473 to 2884 | 23 | 23 | Within the 1.3 kHz that can be told: half a millionth, by the chip's own crystal. 11 multiples from both sides, 11 to 32 dB above their surroundings |
| 2913 to 3184 | 16 | 0 | In four tries each |

- **The tones belong to the frequencies, not to the receiver:** from below and from above, each of those between 2500 and 2884 MHz is equally strong within 3 dB, while they differ among each other by 14 dB. And above 2900 MHz, where the receiver
  works at the same rate as before, they are gone.
- **2464 MHz** was first judged as not there: the program took the sample rate for the usual one, but it was 0.6 % beside it. With its own rate the tone is 5 kHz from its place. The program now draws that line closer.
- **The first run** (with an earlier version) gave the same from 2473 to 2875 MHz. At 23 of its 128 frequencies the receiver was at its limit and gave the same number all along; since then the program tunes anew
  when that happens.
- **The chip's own bit for a locked oscillator** always said yes, up to 3193 MHz. So it proves nothing.
- **What this does not say:** how far other specimens go, or this one when it is warm or cold.

## On its own

`lte_scan` is another program for the Pico W. It finds cells and their numbers without a computer that computes for it. On a real Pico W, eight scans
in a row found the same four cells on three carriers each time, all of them known from the other boards. A scan of three carriers takes some 40 seconds.

```sh
make -C build/pico lte_scan                             # downloads the chip's firmware and puts it into the program: do not pass that on
picotool load -f -x build/pico/lte_scan.elf
./pi5-lte-scan pico 2630 2650 2680                      # carriers in MHz; without any all of band 7, which takes long
```

It shows each cell's frequency, number and strength against everything else around it, not its operator: that takes the SIB1.

- **The Wi-Fi chip does the first step.** A new piece of code in its firmware turns a recording of 32 KB into the 1 MHz around a carrier, 0.8 KB. That is
  one packet instead of 26.
- **The Pico does the rest** (`pico/sync.c`), with whole numbers and 230 KB of memory. Counted in an emulator, it takes 5 ms for a recording and 0.4 s to
  check a place.
- First it looks for the PSS in records from anywhere in the 5 ms in which every cell repeats it. Then it records just when a cell's sync signals
  come, 64 records at a time, up to four times. If the SSS then does not tell the number clearly, it says "unclear" and no number.
- **Cells that send at the same moment** show in one measurement. Those of one station disturb each other alike in every record. So each of the three
  PSS gets its own channel, and an SSS that has been recognised is taken out before the others are read. So two cells with the same PSS (numbers with
  the same remainder by 3) show as well; their strengths come from the SSS, in simulation at most 2.9 dB off in 90 % of the cases. Cells of different
  stations drift against each other in phase, so each PSS is lined up for itself.
- **The crystal** of the Wi-Fi chip moves by some millionths while it gets warm. Each cell found tells it anew.
- **The chip's own tones** are found in the average spectrum and cut out.
- After some changes of channel the chip needs 0.1 s for each request. The program notices, tunes again or starts the chip anew.
- Simulated cells it found, by their strength against everything else in their middle 1 MHz, with the crystal known from a stronger cell: 32 of 32 at
  -10 dB, 9 of 16 at -13 dB, 6 of 16 at -15 dB. Of three nearly equal cells in step, 48 times: all. With four in step, two of them with the same PSS:
  48, 39, 38 and 29 of 48. No number that was not there.
- **Checked against the cell's own message:** on the real Pico one carrier showed a known cell's number at times, and at others a number with the
  same PSS that no other board had read. It is a cell of its own: when the Pico saw it again, a Zero 2 W next to it recorded for two
  minutes and read the cell's MIB and operator with that number. The other cell's number and a third one read nothing in the same recording.

**Scans that remember.** All of band 7 takes nearly two hours that way. So there are rounds (`pico/round.c`):

```sh
./pi5-lte-scan pico 2630 2650 --adaptive                # learns these carriers, then discovers for 10 s; --discover changes that
./pi5-lte-scan pico --adaptive --rounds 20 --every 300  # every 5 minutes, beginning with what it remembers
```

- **First the cells heard before.** Networks keep their time, so one cell found tells when the sync signals of all others are due. Then every record
  holds them, and 64 do as much as a thousand at any time.
- **Then a part of what is unknown**, some seconds in each round: by turns a known carrier at any time in the 5 ms, and a piece of the band in steps
  of 0.5 MHz, which is as near as a PSS needs to show. Only where one does, all carriers around are checked.
- **If nothing is heard of what is usually there**, it is probably another place. Then all known carriers are searched at once, as the same networks
  use them elsewhere. What was known stays, for the way back.
- **The memory only tells where and when to listen.** What counts as a cell is the same as in any other scan. And a cell that was looked for in vain
  is reported as missing: cells do come and go, on the real Pico within minutes.
- **A weak cell's number needs a second round.** Until then it is marked as not confirmed.
- It remembers up to 32 cells until it loses its power.

On a real Pico W a scan of three carriers from scratch takes 36 to 42 seconds, a round from memory 12 to 26, depending on how many carriers have
cells. Half of the cells there come and go within minutes, so rounds differ. To compare strengths, use `snr_db`: `level_db` is at times 10 dB lower
for all cells after a start of the chip.

## Which cell is it? The Pico reads that, too

```sh
./pi5-lte-scan pico 2650 --who                          # each cell's operator; --show: area and identity as well
```

A cell's number (PCI) is one of 504 and says little. Its SIB1 says all, but fills the whole 20 MHz for a millisecond, and a record lasts 0.4 ms. So `pico/ident.c`
tunes the chip right beside the carrier, takes whole recordings of 32 KB and works on them one after the other:

- **First the MIB,** from up to 16 records on top of each other. It tells the cell's width, antennas and the number of the frame.
- **To add up records, the frame's number has to be known,** because it is in the MIB, too. So the Pico tries all 1024. But it decodes only the few with which the records add up
  best. And if another cell on the carrier has been read already, it first looks whether this one says the same: that takes no decoding at all.
- **Then the SIB1.** Its control message says where the data are; then only those are taken, until the checksum is right. As the frames are counted, each record is taken
  exactly where the message is. That is why it needs so few of them: `probe --cells` takes 1736 for each cell, without knowing any of this before.
- **A cell has more than one way** to send this message: on other resource blocks when it has more else to send. So the Pico keeps every way it has seen, and each record
  goes by the one that agrees with what was read so far.
- **Memory:** 150 KB, the same that the search for cells uses at other times. Error correction and frequency transform work in whole numbers.
- **Time:** counted in an emulator, 0.06 s for a record, to which comes the way from the chip, 0.16 s. And up to 1.4 s for each attempt at the MIB of a weak cell. A cell that cannot
  be read takes 10 to 15 s by that. After 45 s the Pico gives up (`took too long`). The first version of this needed more than two minutes on a real Pico, for each such cell. No
  simulation had shown it, because the pretended chip did not count the time for computing.

In simulation, a cell against noise in the whole 20.4 MHz, with a crystal that is known to half a millionth, clocks and an oscillator as on the real Pico, and pauses as it needs them:

| Cell | Strength | Read | Records | After a strong cell |
|---|---|---|---|---|
| 10 MHz, 2 antennas | +3 dB | 24 of 24 | 5 | 24 of 24 |
| | -8 dB | 24 of 24 | 7 | 24 of 24 |
| | -9.5 dB | 24 of 24 | 9 | 24 of 24 |
| | -11 dB | 22 of 24 | 30 | 24 of 24 |
| | -12.5 dB | 19 of 24 | 50 | 20 of 24 |
| | -14 dB | 6 of 24 | 68 | 2 of 24 |
| the same beside a cell of +10 dB | -2 dB | 10 of 20 | 73 | 23 of 44 |
| 20 MHz, 2 antennas | -8 dB | 19 of 20 | 20 | 20 of 20 |
| | -11 dB | 15 of 20 | 63 | 13 of 20 |
| the same beside a cell of +3 dB | 0 dB | 20 of 20 | 6 | 20 of 20 |
| 20 MHz, 4 antennas | -8 dB | 20 of 20 | 17 | 20 of 20 |
| | -11 dB | 16 of 20 | 59 | 13 of 20 |

"After a strong cell" means that one was read before and has told its MIB and the oscillator's error. That makes no difference any more beyond chance.

**The crystal:** an earlier version measured it once more over three seconds, for a better value. On the real chip that made it worse: its clock is off by some microseconds after a
pause or a change of channel, which the simulation did not know. Now nothing is measured across a pause. A strong cell of 1.4 MHz, which has few reference signals, was read 28 times
of 32.

Weaker ones the search does not find anyway. To add up what several observations have recorded gains next to nothing beyond that: it hardly ever fails for want of data.

**On real signals** it has been tried with recordings that a Pico and two Zeros had made for the other decoder (`build/pico_replay`), begun at 12 places of each:

- A cell with its reference signals 2 dB above everything else: read 44 of 48 times, with 5 to 68 records. The other four came to the recording's end.
- A cell at -11 dB: not once in 12 tries, though all 1736 records together do tell its message.
- A cell that sends its SIB1 only at times: read by the Pico's recordings in 10 of 24, else mostly "no SIB1".
- Within a recording it was always the same cell, of the operator that the other decoder had read.

**On a real Pico W, by itself,** it has read two 20 MHz cells of two operators, at 0 and +2 dB, each from 5 records, in 2 and 12 seconds (December 2026). Minutes later
one of them sent no SIB1. The present version, with its limit of 45 seconds, has read a strong cell in 5.5 to 7.5 seconds and a weaker one in 23; a third one, well heard, it could not read.
The very first tries had failed: when a channel gets another frequency for this, the chip's clock begins anew, and the Pico listened at the wrong
time. So now it compares the clocks before and after each change of channel, moves all times it knows by the difference, and finds the cell once more.

## Without a computer: a log of cells

The Pico can observe on its own, on a battery, and keep what it hears until a computer asks:

```sh
./pi5-lte-scan log --start 300 2630 2650    # an observation every 300 s, beginning with these carriers; then unplug it
./pi5-lte-scan log                          # later: all observations; --json for a program, --clear erases them on the Pico
./pi5-lte-scan log --upload https://...     # to your own server, which shows them on a map: see server/
```

- **While it stays at a place** most observations are only a short look at the cells whose identity it knows: if the most likely of them is still there, that will do. All others are observed once an hour
  (`--full 60`, in minutes; 0: every time), and at once if that cell is gone. A cell is heard over some hundred metres to some kilometres, and the position is no
  better than that, so little is lost.
- **An observation** is a round as above: each cell's carrier, number, strength, and how long after the strongest one it sends. Cells it listened for in
  vain are noted, too. On one carrier that time is good to some 0.2 us, or 60 m of the signal's way; the server uses it for the position.
- **Which cells they are:** the first time it hears a cell, the Pico reads the cell's own message, see below: operator, area and identity. It remembers them as
  long as it hears the cell at least every half hour; after that the same number may be another cell's. Cells without a readable message are asked less and less often.
- **The log** (`pico/log.c`) has the last megabyte of the flash: room for about two months of an observation every five minutes. When it is full, the
  oldest go. If the power fails while something is written, only that is lost. This is tested for every single byte.
- **The time.** The Pico has no clock that runs without power. It counts seconds since its start, and a computer that asks it tells it the time. For
  what was observed between two such moments with a break in between, the program works out the earliest and the latest possible time, and shows both.
- **In between it sleeps**: the Wi-Fi chip is off, and of the processor only its timer and memory stay on. For the
  current in this state see below. Many power banks switch off when so little is drawn; batteries on VSYS do not. With such batteries, a computer that is plugged in
  meanwhile sees the Pico only when it wakes up for its next observation.
- **Its battery**, if its board can measure it (`pico/battery.c`): an INA219 at address 0x43 on GP2 and GP3, as on Seengreat's
  [Pico UPS 18650](https://seengreat.com/wiki/108/pico-ups-18650). Then each observation has the voltage and the mean current meanwhile, and `log` shows
  what they are now. There is no percentage: how full a cell is does not follow from its voltage alone. Once an hour the chip goes on measuring while the Pico
  sleeps, so the log has that, too, but only to some mA: worth something if `log` says "no current" on USB with a full battery. From all this `log` works out the
  energy for an observation and how long 1000 mAh would last. By its circuit diagram that board does not switch off at a low current. It charges its battery whenever USB is connected, by the charger's
  data sheet with up to 2 A: use a power supply for that, not the port of a computer.
- **Several Picos on one computer:** `--port` and a part of the name in `/dev/serial/by-id` choose one. Without it the program does not guess. `log` and `pico` should
  work on a Mac as well (`/dev/cu.usbmodem...`); that has been tried only briefly.
- **If an observation does not come to an end,** a watchdog starts the Pico anew, and the log says so.

### Uploading by itself

If you want, the Pico hands its log over on its own, whenever it is near a Wi-Fi network that it knows:

```sh
./pi5-lte-scan log --wifi https://...       # to your own server; asks for the network and its password. Once an hour, or --wifi-every MINUTES
./pi5-lte-scan log --send                   # now, to see whether it works
./pi5-lte-scan log --wifi-off               # no more; erases network, password and key from the Pico
```

- **For this it transmits,** as any Wi-Fi device does, on normal Wi-Fi channels, with the chip's normal firmware. It is off until you set it up. While it listens for
  cells, the chip has the other firmware, as always.
- **It restarts twice for each upload.** Encryption needs the memory that the search for cells uses, and the chip needs its other firmware. The log goes on as if nothing had happened,
  and says when something went wrong: `trouble: wifi: the network is not there`.
- **Only what is new.** After each part that the server has confirmed the log gets a mark, and the next upload begins there. Nothing is erased. Without the network it tries again after the
  same time, and only if there is something to send.
- **The connection is encrypted,** and the server has to show a certificate for its name from one of the authorities in `pico/roots.pem`, those that Cloudflare uses. The Pico does not check whether
  the certificate has run out, as it has no clock. The server's answer then tells it the time.
- **The password lies in the Pico's flash as it is,** and so does the key for the server. Whoever has the Pico can read both. A guest network is a good idea.
- 2.4 GHz with WPA2 or open. A network that asks for something in a browser first, as in hotels, does not work.

This has been tested in parts, and **not on a real Pico yet**: what it sends is the same as what the computer would send; the network code with its encryption (lwIP, mbedTLS), built
for a PC, against a server with a chain of certificates like Cloudflare's, also with lost packets and with wrong certificates, which it refuses; the restarts in the emulator.

> **Privacy:** such a log tells where its owner has been. It is not encrypted in the Pico's flash. Observe others only if they know and agree.

The log, the observations and the reading of messages have been tested with a pretended chip and flash, the whole program with its sleep, USB and watchdog in an
emulator of the RP2040. **On its battery** a real Pico W has kept a log for a whole night: 162 observations, one every five minutes, none missing. Each took some 12 J, or 0.8 mAh of the battery: 39 s at 76 mA. The current
while it sleeps was read as 2 to 3 mA, but its board can only tell it to some 10 mA, so how long a battery lasts is an estimate: 80 hours with 1000 mAh. This was before the short looks, which take less.
**On the move,** with an observation a minute, one took 51 s and 1.0 mAh, as there are always new cells to read. That is 63 mA all in all, or 16 hours with 1000 mAh.
