# A Pico's log on a map

A small server for the log that a Pico W keeps on its own (`pico/log.c`, `./pi5-lte-scan log`). It runs on Cloudflare: a Worker, a D1 database and
the base stations of `../cells/` (Mozilla Location Service, March 2024), and if you like with beaconDB's (below). The Pico's cells have operator and identity, read from the cells' own messages, so
each observation gets a rough position without GPS.

> **This is a record of where somebody has been.** It is yours to protect: use a long password, carry the Pico yourself or only with the consent of whoever does,
> and delete what you no longer need. The map's pictures come from OpenStreetMap, whose server sees which area you look at.

## What it does

- **Takes logs** from devices that have a key: `./pi5-lte-scan log --upload https://...`. Only the key's hash is stored. The same log sent twice makes no doubles.
- **Lets observations help each other:** one by itself jumps, as weak cells come and go. If the Pico rests, each gets the cells of those within half an hour that were made at the same place. On the way they are
  linked by how far one gets meanwhile. Which of the two it is, the cells tell ([measured](../research/README.md#on-foot)).
- **Has newer base stations, if you like:** with a free account at OpenCelliD, 90 % of the positions in Vienna were within 0.7 instead of 1.1 km. See
  [`../research/README.md`](../research/README.md#newer-places-from-opencellid).
- **Works out positions** from the base stations heard: the point nearest to all of them, with a circle that holds the true position in about two of three cases.
  See [`../research/README.md`](../research/README.md) for how good that is: in Vienna, half of the positions were within 318 m, 90 % within 1.8 km. Expect more in Germany.
- **Uses cells that were only heard, too.** Without their message just their number is known, and many stations have one of that number. So such a cell only makes places more likely that are near one
  of them; whose it is, nobody claims. The server looks first at what the same Pico has read there before, then in the Mozilla data, and only for operators whose messages it has read on that carrier.
  In Vienna 90 % of the positions were within 1.1 km that way instead of 1.4 km ([how that was measured](../research/README.md#cells-that-were-only-heard)).
- **Uses the times, too:** a cell is heard 1 us later for each 300 m. So two stations of a network on one carrier tell how much farther one is than the other, if they send in step. If they do not, that
  does no harm. At the one place where it could be checked, the position no longer jumped, but was hardly nearer: half within 208 instead of 218 m. That Pico told whole microseconds only
  ([more](../research/README.md#and-when-they-were-heard)).
- **Shows them** by day, each observation for itself or joined to stays, also of a part of the day only. One line is the way that they tell: each place on it is the middle of those within
  some two minutes, which takes out some of the jumping, but also cuts corners. With a GPS track (a GPX file, which stays in the browser) it shows only what was observed while that was recorded, how far off each one was,
  and half, 68 and 90 % of them. For a picture to pass on the map can be left out; but the shape of a way tells a lot, too. A cell that says no identity, or whose station is not in the data, gives no position; nothing is guessed from
  its number.
- **Deletes** what is older than `KEEP_DAYS` (90), once a day, and all of a device when you press the button.

## Set it up

You need a Cloudflare account; the free plan should do. In this folder, with Node.js 22 or newer and Python 3:

```sh
npm install
npx wrangler login
npx wrangler d1 create cell-map --jurisdiction eu   # stays in the EU; put the database_id it tells into wrangler.toml
npx wrangler d1 execute cell-map --remote --file schema.sql
npm run deploy                           # tells the address
npx wrangler secret put VIEW_KEY         # the map's password, 20 characters or more
node tools/device.mjs pico-001           # a key for a Pico, and what to do with it
```

The name has to be the one that the Pico has: `./pi5-lte-scan log --start 300 --name pico-001`. Then, whenever it is connected:

```sh
./pi5-lte-scan log --upload https://cell-map.YOURS.workers.dev --clear      # erases the Pico's log once all is uploaded
```

Or the Pico uploads by itself, over a Wi-Fi network that it knows (not tried on a real Pico yet; see "Uploading by itself" in the main README). The computer needs the Pico's key file only for this moment:

```sh
./pi5-lte-scan log --wifi https://cell-map.YOURS.workers.dev
```

## Newer stations: beaconDB

The Mozilla data ends in March 2024. [beaconDB](https://beacondb.net) goes on collecting; one cannot download it yet, only ask. With

```toml
BEACONDB = "https://api.beacondb.net/v1/geolocate"      # in wrangler.toml
```

the server asks there for stations that are not in its own data. It is off unless you turn it on, because then somebody else learns that a cell was heard: beaconDB gets the
cell's network, area and identity from Cloudflare's address, no name, no device and no time. By its own word it does not record what is asked. Every answer is kept, 60
days or 14 if there was none, so the same cell is not asked for again; at most 20 at a time.

- **What it adds:** of 40 random German cells of the Mozilla data beaconDB knew all, but it has that data, too. For 8 of them it had newer reports of its own. How many
  cells it has that Mozilla never had, nobody can tell from outside.
- **Why it is not asked for every cell:** its places are newer, but the positions did not get better ([test](../research/README.md#cells-that-were-only-heard)).
- **How sure it is:** its accuracy is only how far apart the reports lie, 50 m if there was one. So the circle here is at least 2.5 km: of 19,000 German cells with a single
  report in the Mozilla data, 68 % had been reported within 2.2 km of their station.

If your database is older than this, `npx wrangler d1 execute cell-map --remote --file schema.sql` adds the tables that are missing; do that before you deploy.

## Try and test

`npm test` runs the whole server on your computer, in Cloudflare's own runtime and without an account. For `npm run dev` put `VIEW_KEY=...` into `.dev.vars` and the
schema into the local database: `npx wrangler d1 execute cell-map --local --file schema.sql`.

It has been tested that way and at Cloudflare, with made-up observations. The first observations of a real Pico W have arrived, too. In the first minute after deploying some
requests may still fail.
