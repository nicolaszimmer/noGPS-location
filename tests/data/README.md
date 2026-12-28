# Test recordings

Downlink of LTE cells that do not exist (test network codes 001 and 999), made with srsRAN 4G's base station code. None was
recorded over the air. Each file: 2 ms at 20 MS/s, I and Q as signed bytes, xz. Two paths per antenna port, 3 kHz offset, noise
at 14 dB, spectrum mirrored as the chip gives it.

| File | PCI | Width | Ports | Control message |
|---|---|---|---|---|
| `fdd-20MHz-4ports.xz` | 397 | 100 blocks | 4 | 1A, localized |
| `fdd-10MHz-2ports-spread.xz` | 87 | 50 blocks | 2 | 1A, distributed |
| `fdd-3MHz-1port.xz` | 11 | 15 blocks | 1 | 1A, localized |
| `tdd-20MHz-2ports-1C.xz` | 201 | 100 blocks | 2 | 1C |

`sib1-10MHz-2ports.xz` is no recording but what the base station sends: subframe 5 of the frames 0, 2, 4 and 6 of 80 ms with the four versions
of SIB1 (PCI 397). Port, symbol, tone; real and imaginary part as signed bytes, 70 is 1. `lte_gen.c` as a library plays it.
`sib1-20MHz-4ports.xz`, likewise: PCI 88, the first message of `system-information.json` that is 32 bytes long, on 5 resource blocks with a control region of one
symbol; `sib1-20MHz-4ports-busy.xz`: the same message on 6 with a control region of two.

`system-10MHz-2ports.xz`, likewise, is a cell whose SIB1 has a timetable: its four versions, then SIB2 and SIB3 (subframes 0 and 1 of
frame 0 of every 16), SIB5 (subframes 3 and 4 of frame 1 of 32) and SIB4 with SIB7 (subframe 6 of frame 2 of 64).

`system-information.json`: 70 random but valid messages, SIB1 and others, and what is in them. Encoded by
[pycrate](https://github.com/pycrate-org/pycrate) from 3GPP's ASN.1 definition of them (36.331).

srsRAN's code needed one correction for them: its base station puts the sync signals where FDD has them, also in TDD.
