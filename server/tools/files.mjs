// SPDX-License-Identifier: AGPL-3.0-or-later
// What the server needs from elsewhere: the base stations of cells/, unpacked, and Leaflet for the map. Files in cells/own/ (research/build_cells.py --newer) count more
// than those of the same name in cells/; where they come from is shown on the map.
import {execFileSync} from "node:child_process";
import {copyFileSync, existsSync, mkdirSync, readFileSync, readdirSync, writeFileSync} from "node:fs";

const here = new URL("..", import.meta.url).pathname, from = new URL("../../cells/", import.meta.url).pathname;
mkdirSync(`${here}public/cells`, {recursive: true}), mkdirSync(`${here}public/vendor/images`, {recursive: true});
const own = existsSync(`${from}own`) ? readdirSync(`${from}own`) : [];
for (const file of new Set([...readdirSync(from), ...own].filter(f => f.endsWith(".bin.xz"))))
  writeFileSync(`${here}public/cells/${file.slice(0, -3)}`,
    execFileSync("python3", ["-c", "import lzma,sys; sys.stdout.buffer.write(lzma.open(sys.argv[1]).read())", from + (own.includes(file) ? "own/" : "") + file], {maxBuffer: 2 ** 26}));
writeFileSync(`${here}public/sources.json`, JSON.stringify(own.filter(f => f.endsWith(".json")).sort().map(f => ({country: f.slice(0, -5), ...JSON.parse(readFileSync(`${from}own/${f}`))}))));
for (const file of ["leaflet.js", "leaflet.css"]) copyFileSync(`${here}node_modules/leaflet/dist/${file}`, `${here}public/vendor/${file}`);
copyFileSync(`${here}node_modules/leaflet/LICENSE`, `${here}public/vendor/LICENSE`);
