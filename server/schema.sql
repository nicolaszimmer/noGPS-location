-- SPDX-License-Identifier: AGPL-3.0-or-later
-- One key for each Pico, only its hash is stored.
CREATE TABLE IF NOT EXISTS devices (name TEXT PRIMARY KEY, key_hash TEXT NOT NULL UNIQUE);
-- An observation. start and second: as the Pico counts them; the same log can be sent again without doubles. at, at_latest: seconds since 1970, between them it was.
CREATE TABLE IF NOT EXISTS observations (
  device TEXT NOT NULL, start INTEGER NOT NULL, second INTEGER NOT NULL, at INTEGER NOT NULL, at_latest INTEGER NOT NULL,
  battery_mv INTEGER, battery_ma REAL, cells TEXT NOT NULL,
  lat REAL, lon REAL, radius INTEGER, stations INTEGER, unknown INTEGER,
  PRIMARY KEY (device, start, second)
) WITHOUT ROWID;
CREATE INDEX IF NOT EXISTS by_time ON observations (device, at);
CREATE INDEX IF NOT EXISTS by_age ON observations (at_latest);
-- What beaconDB has said about a cell that is not in ../cells/: network, area and cell; where it is, or nothing; when it was asked.
CREATE TABLE IF NOT EXISTS elsewhere (cell TEXT PRIMARY KEY, lat REAL, lon REAL, reach REAL, asked INTEGER NOT NULL) WITHOUT ROWID;
-- Which cells a device has read, with the carrier and the number they had: for cells that it hears later without their message.
CREATE TABLE IF NOT EXISTS numbers (
  device TEXT NOT NULL, earfcn INTEGER NOT NULL, pci INTEGER NOT NULL, plmn TEXT NOT NULL, cell_id INTEGER NOT NULL, seen INTEGER NOT NULL,
  PRIMARY KEY (device, earfcn, pci, plmn, cell_id)
) WITHOUT ROWID;
