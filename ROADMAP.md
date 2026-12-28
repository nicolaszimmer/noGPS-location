# Roadmap

What comes next, in this order. Nothing here works yet; what does is in the [README](README.md).

## The logger on the Pico W

1. **What it takes while it sleeps.** The energy of an observation is measured ([docs/pico-w.md](docs/pico-w.md#without-a-computer-a-log-of-cells)), the current in between only to some 10 mA. That decides how long
   a battery lasts. It takes a better meter.
2. **Wi-Fi upload by the Pico itself.** Written, and tested without a Pico. Open: whether the real chip changes between the two firmwares and joins a network, and what an upload costs
   the battery.
3. **Weak cells.** In simulation the Pico now reads nearly all that its search finds. Open: whether real ones are so, among stronger cells on the same carrier.
4. **Sampling by movement.** While it stays at a place, only short looks. Open: how much that saves on the real Pico.
5. **SIB5 as a hint: probably not worth it.** A cell names the operator's other frequencies, so the Pico could listen there first. But it hears band 7 only, and of the seven carriers that a real
   cell named one was in that band. In simulation the search through the whole band takes some seven minutes of listening once; what has been found is remembered. Carriers that are known,
   for example from `scan --neighbours` on a Pi 5, can be given to it: `log --start 300 2630 2650`. It becomes worth it with a chip that hears more bands.

## The position

6. **Stations on one side only.** Then the position is drawn there, on the [first walk](research/README.md#on-foot) by some 200 m. Not solved.
7. **More places.** Two walks in one city and drives through another one are not much. With a Pico, a GPS track and `research/track.py` everybody can add a line, without telling where it was.
8. **Bands below 2 GHz,** where most cells are, need another chip.

## Watching a place

9. **Which cells are new, gone or changed.** A comparison of an observation with all earlier ones of the same place, on the [server](server/README.md). First for research, and as the base for noticing
   [what does not belong there](README.md#other-uses). Open: how often an ordinary network looks unusual. Without that number no alarm means anything.
