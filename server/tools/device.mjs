// SPDX-License-Identifier: AGPL-3.0-or-later
// A key for a Pico: node tools/device.mjs pico-001. It is shown once; the server only gets its hash.
import {createHash, randomBytes} from "node:crypto";

const name = process.argv[2] ?? "";
if (!/^[A-Za-z0-9_.-]{1,15}$/.test(name)) throw new Error("a name: up to 15 letters, digits, - _ .");
const key = randomBytes(32).toString("base64url"), hash = createHash("sha256").update(key).digest("hex");
console.log(`1. Tell the server, once:\n   npx wrangler d1 execute cell-map --remote --command "INSERT OR REPLACE INTO devices VALUES ('${name}', '${hash}')"\n
2. Keep the key where the log is uploaded, readable for you alone:\n   (umask 077; mkdir -p ~/.config/pi5-lte-scan; echo '${key}' > ~/.config/pi5-lte-scan/${name}.key)`);
