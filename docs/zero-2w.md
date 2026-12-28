# The Zero 2 W

The Zero W, the 3B and some Zero 2 W have another chip, the BCM43430A1 (`sudo dmesg | grep brcmfmac` says `BCM43430/1`). On a real
Zero 2 W the patched firmware records raw samples: 8192 at most, a fifth of the Pi 5's, with 13 bits each for I and Q, at 20.4, 40.8
or 81.6 MS/s. Its oscillator locks at all frequencies of band 7.

**It reads the cells' own messages: operator, area and identity.** The first were two 20 MHz cells of two operators, both read in one
run of three and a half minutes, with the board beside a wall. The weaker one was 11 dB below everything else in the recordings.
Nothing is concluded from the frequency; each message has a checksum of its own.

```sh
sudo ./pi5-lte-scan probe ~/probe           # which cells are there? About four minutes; the Wi-Fi is off meanwhile
./pi5-lte-scan probe ~/probe --report       # then; minutes to an hour, the Wi-Fi stays on
sudo ./pi5-lte-scan probe ~/listen --cells 2650000:397      # the messages of these cells (kHz:PCI, with commas between)
./pi5-lte-scan probe ~/listen --report      # operator; with --show area and identity, which tell where you are
```

**How, with so little memory?** A record is 0.4 ms long, but a message fills 1 ms, and a single record of a weak cell shows nothing.
But a cell repeats itself: the MIB counts the frames and is otherwise the same, and the SIB1 comes in four versions that return every
80 ms. So the chip records 1736 times at chosen places of the cell's frames, and `dsp/stack.c` lays all of them on top of each other.
For that it needs the time of each record to a microsecond, which the patch takes from the chip's own clock, and the carrier's
frequency to some hundred Hz, which the reference signals tell. In simulations it reads messages 18 dB below the noise.

The measurement runs on its own, as these boards have no cable: your connection pauses or breaks, and if the Wi-Fi does not come back, the Pi
reboots. The recordings of a `probe` take 220 MB, those of a cell 57 MB. The first report tells

- whether the oscillator locks at each frequency (the chip's own lock bit),
- the sample rate, measured with the chip's own clock,
- how well the receiver is balanced,
- whether the recordings hold any LTE, and which cells of band 7. Only a cell's own sync signals count.

The records of the search do not begin at random. They step through the 5 ms in which every cell sends its
sync signals once, and the search (`dsp/fold.c`) adds up all of them by their times. It first looks for LTE's 0.5 ms rhythm, which
the chip's own disturbances do not have. In simulations it sees this rhythm 18 dB below the noise, and reads the number of a cell
13 dB below it.

Cells of one station send their sync signals at the same moment on the same tones, and disturb each other alike in every record: more
records do not help. So the search works out one channel for each of the three PSS, and takes every SSS it has recognised out before it
reads the others. Of three nearly equal simulated cells in step, 96 times, it finds 94, 90 and 87; without this it was 50, 32 and 15.
Two cells with the same PSS, numbers with the same remainder by 3, are told apart by their SSS in the same way: both were found in 56 of
64 cases, before in none.

The crystal drifts while the board warms up: on a real Zero 2 W by 0.8 ppm during one survey. So each recording is searched with the value
measured in it. With another recording's, one cell's first sync signal reached 14 instead of 73.

**Transmitting:** on this chip the original firmware plays test tones after every change of channel: 61 of them, counted in an
emulator. The patch (`firmware-src/bcm43430.c`) leaves only the receiving part of that calibration on every channel but 1, which
keeps its normal Wi-Fi frequency. With it the same run counts none.
