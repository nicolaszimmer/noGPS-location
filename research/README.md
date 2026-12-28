# Position from base stations

`pi5scan/locate.py` turns the cells of a scan into a position. No network connection, no signal strengths, no map matching:
it only needs to know which base stations are in reach.

## How it works

1. **Look up the station, not the cell.** A cell identity has 28 bits: 20 for the base station, 8 for the cell on it. The scanner
   looks up the station alone. Operators add and rename cells all the time; the stations stay. In Edinburgh (drives of 2025 and
   2026, database of 2024) 76 % of the cells were in the database, but 96 % of the stations.
2. **Eight bytes per station.** The country files hold one sorted 64-bit number per station: network, number, position,
   and a class that says how well its cells' positions agree. Germany takes 1.0 MB, small enough for the flash of a Pico W.
3. **The geometric median.** The estimate is the point with the smallest sum of distances to all stations heard. An average
   would follow a wrong entry; the median hardly moves. Surer stations count more.
4. **A radius.** It is meant to contain the true position in 68 % of cases.

## How it was measured

```sh
research/accuracy.py vienna Vienna-full-4G-5G-dataset-v1.0.5.zip
research/accuracy.py edinburgh 276814f83450.csv
```

Two public drive tests have both cell identities and GPS positions:

- [Vienna 4G/5G Drive-Test Dataset](https://doi.org/10.5281/zenodo.21372657) (CC BY 4.0): a scanner that reads SIB1 from
  every cell, like this project. Its three band 7 carriers (2630, 2650, 2680 MHz) are all in the Pi's reach. Only cells with a
  signal-to-interference ratio of at least -4 dB count, about what this decoder needs. Cells heard within 15 seconds and 150 m make
  one position.
- [Melrose Networks' Edinburgh dataset](https://github.com/melrosenetworks/cellular-mobility-research-dataset): a phone, one
  cell at a time, band 7 only.

| | places | found | 50 % | 68 % | 90 % | inside the radius |
|---|---|---|---|---|---|---|
| Vienna, all | 5813 | 99.6 % | 318 m | 520 m | 1836 m | 70 % |
| 1 station heard | 1878 | | 357 m | 561 m | 2299 m | 64 % |
| 2 stations | 2281 | | 353 m | 767 m | 2460 m | 63 % |
| 3 or more | 1633 | | 271 m | 359 m | 724 m | 84 % |
| Vienna without operator B | 5606 | 98.3 % | 265 m | 389 m | 824 m | 78 % |
| Edinburgh, 1 station | 46060 | 95.3 % | 705 m | 1082 m | 2194 m | 72 % |

The radii come from Edinburgh alone; Vienna is the test of them. The geometric median was chosen among eight ways to combine
stations in Vienna; it was the best or second best at the median and at 68 % on odd and on even days.

**Operator B** (Drei) has two network codes with separate numbers, and the data set does not say which one a cell sends. The
real scanner reads it from the cell, so results should be nearer to the row without B.

### What did not help

`research/strength.py`, the same places of Vienna without operator B:

| | 50 % | 68 % | 90 % |
|---|---|---|---|
| as it is: no strengths | 265 m | 391 m | 829 m |
| a station's weight is halved for each 6 dB that it is weaker | 277 m | 398 m | 804 m |
| for each 20 dB | 274 m | 396 m | 812 m |
| only the strongest station | 284 m | 408 m | 829 m |
| 30 % of the way from the station to the middle of where the single cell was reported | 261 m | 388 m | 856 m |
| all of the way | 303 m | 430 m | 1022 m |

- **Signal strengths** make the typical position a little worse and the far-off ones a little better. In a city a strong signal rather says which way an antenna looks and
  what stands between than how near it is. So they are recorded, but not used for the position.
- **The single cell's own middle,** which is on the side that its antenna looks to, gains nothing worth a file many times as large.
- Both may be different where the stations are farther apart than in Vienna.

What this does not show:

- **Other places.** The database's positions agree less elsewhere. Share of stations whose cells typically lie within 400 m of their
  median: Austria and Switzerland 31 %, United Kingdom 24 %, United States 20 %, Germany 18 %. Expect larger errors there.
- **The United States.** No open drive test with cell identities was found. In the chip's reach are only bands 30 and 41.
- **Indoors, at rest.** Both data sets are from cars.
- **Many places with a real Pi.** The cells here were heard by better receivers with roof antennas. The first and so far only try with
  a Pi 5: 323 m off with two stations heard, inside the radius of 430 m.

## Newer places from OpenCelliD

Stations move, or the Mozilla data has them in a wrong place, and it ends in March 2024. [OpenCelliD](https://opencellid.org) gives its data to everybody with a free account: every day anew, and only cells that
were seen in the last 18 months. Combined with the Mozilla data it halves the large errors:

| Test days in Vienna, 2243 to 2255 places | Half within | 68 % | 90 % |
|---|---|---|---|
| The stations read, Mozilla | 306 m | 439 m | 1.4 km |
| The stations read, both | 271 m | 384 m | 0.9 km |
| With the cells only heard, Mozilla | 281 m | 403 m | 1.1 km |
| With the cells only heard, both | 251 m | 364 m | 0.7 km |

- **How they are combined:** each cell's newer place, and what only Mozilla has stays: OpenCelliD alone has 393 of the 486 stations heard there, Mozilla 471, both together 485. If the two put a station
  more than 1.5 km apart, OpenCelliD is believed.
- **In Germany** (December 2026) that gives 12,000 more stations, among them those of 1&1, which the Mozilla data does not have. Of those in both 10 to 15 %, depending on the network, are more than 1.5 km from where
  Mozilla has them.
- **It has no numbers of LTE cells.** Its documentation says that it has, but the field is empty or 0 in all 255,707 LTE cells of Germany and Austria. So the numbers above still come from Mozilla.

It is not part of this repository, as its licence is another one (CC BY-SA 4.0: name the source, pass on under the same licence). Download your country's file (262 for Germany) and build your own:

```sh
python3 research/build_cells.py MLS-full-cell-export-final.csv.gz DE 262 --newer 262.csv.gz     # writes cells/own/DE.bin.xz
```

All programs here take that file first, the server's map too, after `npm run deploy`. The map then names the source.

## Your own way: a Pico against GPS

Vienna and Edinburgh were measured with other receivers. How good are the positions of a real Pico where you are? Take it along with an observation a minute, and record a GPS track
meanwhile, with a phone or a sports watch. An hour gives some 50 places; best with parts on foot, on wheels and standing.

```sh
./pi5-lte-scan log --start 60                           # before; then on its battery, and do not switch it off until it is back: its clock runs only so long
./pi5-lte-scan log --json > way.json                    # afterwards
python3 research/track.py way.gpx way.json              # the track, exported as GPX
```

**Are the stations in step?** The server uses the times of the cells ([how](#and-when-they-were-heard)), and that helps only if they are. A cell that is 300 m farther away is heard 1 us later, and the Pico notes when it hears each one. On one carrier these times were steady: during a night at a
window two stations of a network kept 4.0 us between them, with no drift, and other pairs as well. Networks seem to send in step. So `track.py` compares the measured differences between stations
with those that the track gives. Near 0, or always the same: three stations would give a position. Between carriers the times are only good to some 20 us, as the chip's clock begins anew.

It compares the middle of each observation with the track: once the stations read alone, once with the cells that were only heard, as the server does it. It also counts how many of the cells
read have their number in the Mozilla data, which is hardly known for Germany. **Everything stays on your computer.** The output has distances and numbers of cells, but no places, times of day or
identities, so it can be shown to others. The two files themselves cannot.

### On foot

The first such walk (December 2026): 6.4 km in an hour and a half through a large German city, a real Pico W on its battery in a bag, an observation a minute. It took 44 s for one in the middle, and read at least one cell's
identity in 70 of 75. For 66 the track tells the place, two pauses included:

| | Mean | Half within | 68 % | 90 % | Farthest | In the circle |
|---|---|---|---|---|---|---|
| The stations read alone | 412 (394) m | 424 (401) m | 484 (500) m | 734 (736) m | 0.8 (0.9) km | 88 (85) % |
| All cells of the half hour, as the server did it at first | 502 (623) m | 476 (595) m | 643 (834) m | 894 (1101) m | 1.3 (1.6) km | 41 (29) % |
| Linked by the way | 364 (381) m | 315 (328) m | 440 (474) m | 675 (686) m | 0.7 (0.8) km | 66 (65) % |
| And with the tables [by density](#how-far-a-station-is-heard), as it does it now | 354 (364) m | 316 (315) m | 441 (438) m | 655 (639) m | 0.8 (0.8) km | 74 (70) % |
| The same without the times | 383 (402) m | 356 (351) m | 484 (497) m | 643 (683) m | 0.8 (0.9) km | 69 (60) % |
| The line that the map draws through these positions | 330 (344) m | 316 (310) m | 391 (403) m | 595 (561) m | 0.8 (0.7) km | 80 (74) % |

With the stations in `cells/`; in brackets with the newer ones from OpenCelliD, which are the better ones at the window from below. Each observation is compared with the place 30 s after its begin, about its middle.

**Each number is the mean of 19 calculations.** What is linked is laid on a grid, and where that lies depends on how much from before the walk goes into the calculation. That alone moves the mean error by up to 25 m and the half
by up to 37 m. So the calculation was done with 0, 5, 10 and so on up to 90 minutes from before.

- **What was wrong:** an observation also got the cells of others that were probably made at the same place, and the rule for that had been found at a window. On foot two strong cells accompany one for
  kilometres, and that was enough for it: in the middle 15 others came in, made 8 minutes earlier or later.
- **Now** the server first looks whether the Pico rests: then most observations of the half hour before and after heard much the same cells, and these are put together as before. If not, each observation by itself says how
  likely each place is, and these maps are linked by how far one gets meanwhile, forward and backward (`linked()` in `heard.js`). The fewer cells two of them have in common, the farther it may have gone.
- **Linking helps on wheels, too.** On the drives through Vienna, with an observation a minute at 1500 places, half are within 214 instead of 236 m and 90 % within 777 instead of 841 m; with one every five minutes nothing
  changes. At the window nothing changes either: half within 170 instead of 174 m, 90 % within 405 instead of 433 m.
- **The error has a direction,** and only half of that is solved. With OpenCelliD's places the positions were 320 m too far to one side on average; linked it is 175 m, and by density 200 m. Where all stations heard stand on one side, the position is drawn there. On a
  made-up way (`server/test/heard.test.mjs`) this can be seen by itself: less than 110 m off all along, but 300 to 400 m at both ends, where nothing is heard from beyond. The places of the stations are not shifted: against
  18,300 sites for mobile phones in OpenStreetMap (from Overture Maps, December 2026) Germany's 111,000 stations in `cells/` have no more than 4 m in common.
- **The times** help on the way, but less than it seemed as long as the observations were mixed. In 11 of 12 cases two stations of a network were heard as far apart as their distances ask for, to within 3 us.
- **The circle** is made for 68 % and holds 61 to 82 % here and at the window, but 86 to 91 % in Vienna: it is too large there.
- **Neighbouring observations are not independent** of each other, so 66 of them say less than it seems. And the numbers in the program were chosen with this walk, the window and Vienna together. So there was a second walk.

**The second walk** (a day later): 4 km in 53 minutes, 82 % of it more than 300 m away from the first. All versions had been fixed before it. As nearly every cell was new, an observation took longer: 27 of them, up to three
minutes apart.

| | Mean | Half within | 68 % | 90 % | Farthest | In the circle |
|---|---|---|---|---|---|---|
| The stations read alone (25 places) | 245 (231) m | 216 (194) m | 288 (261) m | 411 (417) m | 0.7 (0.7) km | 92 (92) % |
| All cells of the half hour, as at first | 187 (170) m | 189 (166) m | 208 (224) m | 314 (290) m | 0.4 (0.4) km | 67 (56) % |
| Linked by the way | 179 (163) m | 164 (180) m | 215 (214) m | 363 (323) m | 0.5 (0.4) km | 93 (97) % |
| And by density, as it does it now | 176 (152) m | 183 (163) m | 218 (196) m | 280 (259) m | 0.4 (0.3) km | 96 (94) % |
| The same without the times | 188 (158) m | 176 (162) m | 211 (203) m | 349 (257) m | 0.4 (0.3) km | 100 (100) % |
| The line through these positions | 168 (145) m | 169 (132) m | 209 (183) m | 280 (242) m | 0.3 (0.3) km | 97 (96) % |

- **It is far better than the first,** with any of these ways: where one walks matters more than how it is calculated. All have only 60 m in common to one side here, so the 175 to 200 m of the first walk belong to that area and
  not to the method.
- **Linking repairs what went wrong on the first walk, and does not do more than that:** here nothing had gone wrong, and the mean error is 7 or 8 m smaller than with the first way, which can be chance. But the circle holds
  the place now.
- **By density** the mean error is smaller on both walks: by 10 and 3 m, with OpenCelliD's stations by 17 and 11 m. Mostly the far-off positions gain. Each of the four alone could be chance.
- **The times** make it smaller, too, on both: by 29 and 12 m, or 38 and 6 m.
- **The line** that the map draws is nearer to the true way than the positions it is made of: each place on it is the middle of those within some two minutes. Those two minutes were chosen on these two walks.

## Other countries

`cells/` comes from the last export of the Mozilla Location Service (March 2024, 22.8 million LTE cells, public domain).
Any country in it can be built:

```sh
research/build_cells.py MLS-full-cell-export-final.csv.gz FR 208
```

It needs a line in `FRAMES` (borders) in that script and in `COUNTRIES` (country codes) in `pi5scan/locate.py`.

## Whose cell is it, if it does not say so?

The SIB1 of a cell cannot always be read, and without it its operator is unknown. The Mozilla export holds the cell number (PCI) of 84 % of Germany's LTE cells.
`cell_numbers.py` takes the place from cells whose identity was read, and lists which networks have a cell of a given number around it:

```sh
python3 research/cell_numbers.py ~/listen 397,398
```

**This is a hint and never a proof.** There are only 504 numbers, so it also prints how many cells chance alone would give. It works better
the other way round, as a check: if a cell's identity was read, the data should have the same number for it. Operators do renumber
their cells, and the data ends in March 2024. It has no frequencies.

## Cells that were only heard

A cell's number (PCI) is known long before its message can be read, and weak cells never get that far. Do they help to find the position, although there are only 504 numbers? The Mozilla
export has numbers for most cells, so `cells/XX-numbers.bin.xz` says which stations have a cell of which number (`build_numbers.py`; only entries seen since 2019).

```sh
python3 research/heard.py Vienna-full-4G-5G-dataset-v1.0.5.zip | node research/heard.mjs
```

The scanner of the Vienna drives knows every cell's identity. Here it is hidden for those weaker than -4 dB. Learned from six days, tested on four others:

| Test days | Places | Half within | 68 % | 90 % |
|---|---|---|---|---|
| The stations read, as `locate.py` does it | 2243 | 306 m | 439 m | 1.4 km |
| With the cells that were only heard | 2243 | 268 m | 395 m | 0.9 km |
| The stations read, where two or more others are heard | 352 | 320 m | 457 m | 1.4 km |
| With those | 352 | 266 m | 375 m | 0.8 km |

- **Nothing is decided** (`server/src/heard.js`). Such a cell speaks a little for every place near one of the stations that have its number. No identity comes out of it, and none is claimed.
- To decide would be wrong too often: if just one station within 1.5 km has the number, it was the right one in 83 % of the cases. That grows to 90 % if numbers count first that the same device
  has read before, together with the cell's identity.
- **The numbers in the export age.** Operators change them: of one Austrian operator's cells 91 % still had theirs, of another's 61 %, of the third's 5 %. In Germany it may be the least: of 21 cells that
  one Pico read in one city, 3 had theirs.
- **At one place other cells are heard each time,** and the position jumps with them. So the server joins an observation with those up to half an hour before and after it that share at least two cells and enough
  of all that they heard (`joined()` in `heard.js`). On the first night of a real Pico at a window, 162 observations, half of the cells of the shorter one were asked for. That left 2 of 10 jumps of more than 400 m, and the
  farthest position was 0.75 km from the best one instead of 1.1 km. A [walk](#on-foot) then showed that this is not enough; now it is two fifths of all cells that the two heard. And on the move
  the observations are not put together any more, but [linked](#on-foot).
- **At least one cell has to be read.** With numbers alone, and a last position up to 3 km away, half of the positions were 1.5 km off or more.
- If the identity of every cell heard were known, it would not be better: half within 281 m, 68 % within 419 m, against 281 and 403 m with the tables of that time.

### How far a station is heard

That depends on how densely they stand. `distances.mjs` counts it on the first six days, for operators A and C: how many of the stations at a distance are read,

| The third nearest station of the network is | 200 to 400 m | 400 to 600 m | 600 to 800 m | 800 to 1000 m | 1.0 to 1.3 km |
|---|---|---|---|---|---|
| under 450 m away | 8.1 % | 1.6 % | 0.4 % | 0.1 % | 0.0 % |
| 450 to 700 m | 19 % | 8.0 % | 2.2 % | 0.8 % | 0.7 % |
| farther | 4.4 % | 11 % | 11 % | 8.0 % | 4.0 % |

So one table of distance cannot be right everywhere. Dividing the distance by the root of that spacing says best what was read on the other four days, better than the spacing itself or none (mean logarithm -3.93, -4.04
and -4.14). The server does so, with the spacing from its own files. What that brings, with the stations of OpenCelliD:

| Half / 90 % within | One table | By density |
|---|---|---|
| Vienna, one a minute, 1500 places | 214 / 777 m | 206 / 658 m |
| Vienna, one every five minutes, 329 places | 243 / 831 m | 228 / 783 m |
| The first [walk](#on-foot) with a real Pico, 66 places | 328 / 686 m | 315 / 639 m |
| The second one, 27 places | 180 / 323 m | 163 / 259 m |
| At home with a real Pico, 1405 observations of three days | 201 / 295 m | 214 / 295 m |

- **In Vienna it helps. For a real Pico it helps a little:** on both walks the mean error is smaller, by 17 and 11 m, and the far-off positions are nearer. At home it is 13 m larger, and with the stations in `cells/`
  16 m smaller. Each of these can be chance, and home is one place, however many observations it has.
- The tables have seen neither the walks nor the home.

### And when they were heard

A cell that is 300 m farther away is heard 1 us later. When it was sent nobody says. But where the stations of a network send in step, the difference between two of them says how much farther one is
than the other, and three of them give a position. It needs no message, only a second cell on the same carrier: with each change of carrier the chip's clock begins anew.

**At one real place,** the window from above, whose position is known: four stations of one network were 0.2 to 1.5 km away. The differences of their times, in the middle of a night's values, were what
the distances ask for, to within 1.3 us, and in step for hours. For the position, 186 observations of a night and a morning:

| | Half within | 68 % | 90 % | Farthest | Jumps of more than 400 m | In the circle |
|---|---|---|---|---|---|---|
| Without the times | 218 m | 291 m | 373 m | 836 m | 3 | 62 % |
| With them | 208 m | 264 m | 378 m | 529 m | 0 | 56 % |
| If they had been exact | 137 m | 259 m | 361 m | 433 m | 0 | 68 % |

So they kept the position from jumping, and hardly did more. The reason is in the last line, for which the measured differences were replaced by those that the distances ask for: this Pico still rounded
to whole microseconds, 300 m. One difference that should have been 2.3 us was 1 or 2 us each time. Its program is finer now, but how much of the last line that brings has not been measured by itself. It is one place and
one network, so not a proof that others are in step.

**In Vienna** the scanner noted no times. But the phones did note their timing advance, which tells how long the signal's way really was. For two operators it was the straight line and 135 or 81 m, 68 % of the
squares within 81 or 63 m of that and 90 % within 144 or 110 m. So houses do not spoil this. For the third it was 189 and 353 m; the reason may be the places that the data set gives for its cells. With
detours as these two have them, and the Pico's own errors, times can be computed for the scanner's places (`times.py`, `times.mjs`); the cells heard and the errors of the stations' places are real:

| Mean distance from the true place, with OpenCelliD's stations | Two stations on a carrier (442 places) | Three or more (52) |
|---|---|---|
| Without the times | 393 m | 634 m |
| Rounded to 1 us, as the Pico did at first | 378 m | 546 m |
| As it does now | 378 m | 538 m |
| If the stations were not in step at all | 394 m | 637 m |
| If they were 3 us apart | 400 m | 658 m |

- **It helps where several stations of one network are heard,** and in Vienna that was the case at one place in twelve. A carrier often has several cells of one station: these say nothing.
- **It does no harm if the stations are not in step.** Then their times fit no place at all, and the server takes no notice of them.
- **What limits it now** are the places of the stations in the data, which are off by some 100 to 200 m themselves.

**Is beaconDB newer?** Its places are: of 70 random cells of the drives, 51 had another place there than in the Mozilla export. That did not make the positions better: where one of these cells was the
strongest, half were within 304 m with beaconDB's place of the cell and 316 m with the station from `cells/`, 68 % within 604 and 514 m. It takes no notice of a cell's number, and cannot be
downloaded, so it cannot say which stations have one.
