/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* A sector: a head (magic, number of the sector since the log was begun, boot, checksum), then entries one after the other: kind, bytes of the body,
 * checksum, body, filled up to whole words. A sector ends where nothing is written or a checksum is wrong. */
#include "log.h"

#include <string.h>

enum { first = settings_sectors, last = log_sectors - 1, head_bytes = 12, entry_head = 4 };
static const uint32_t magic = 0x474c3550, settings_magic = 0x45533550;	/* P5LG, P5SE */
static struct { uint32_t number; int sector, at, before; uint16_t boot; bool any; } newest;	/* number: of the sector written now; before: so many older ones */

static uint16_t sum(const uint8_t *b, int n, uint16_t crc)
{
	for (; n > 0; n--) {
		crc ^= (uint16_t)(*b++ << 8);
		for (int k = 0; k < 8; k++) crc = (uint16_t)(crc & 0x8000 ? crc << 1 ^ 0x1021 : crc << 1);
	}
	return crc;
}

static uint32_t word(const uint8_t *b) { return b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24; }
static const uint8_t *sector(int s) { return log_flash + (uint32_t)s * log_sector; }

static bool head(int s, uint32_t *number, uint16_t *boot)
{
	const uint8_t *b = sector(s);
	if (word(b) != magic || sum(b, 10, 0) != (b[10] | b[11] << 8)) return false;
	*number = word(b + 4), *boot = (uint16_t)(b[8] | b[9] << 8);
	return true;
}

/* The entry that begins there. false: none */
static bool entry(const uint8_t *s, int at, enum log_kind *kind, const uint8_t **body, int *bytes)
{
	if (at + entry_head > log_sector) return false;
	const uint8_t *e = s + at;
	if (e[0] == 0xff || at + entry_head + e[1] > log_sector || e[1] > log_longest) return false;
	if (sum(e + entry_head, e[1], sum(e, 2, 0x1d0f)) != (e[2] | e[3] << 8)) return false;
	*kind = (enum log_kind)e[0], *body = e + entry_head, *bytes = e[1];
	return true;
}

static int after(int at, int bytes) { return at + ((entry_head + bytes + 3) & ~3); }

static void program(uint32_t at, const uint8_t *b, int n)
{
	uint8_t page[log_page];
	while (n > 0) {
		const int in = (int)(at % log_page), now = n < log_page - in ? n : log_page - in;
		memset(page, 0xff, sizeof(page)), memcpy(page + in, b, (size_t)now);
		log_program(at - (uint32_t)in, page);
		at += (uint32_t)now, b += now, n -= now;
	}
}

static bool blank(int s, int from)
{
	const uint8_t *b = sector(s);
	for (int k = from; k < log_sector; k++) if (b[k] != 0xff) return false;
	return true;
}

void log_open(void)
{
	memset(&newest, 0, sizeof(newest));
	for (int s = first; s <= last; s++) {
		uint32_t number;
		uint16_t boot;
		if (head(s, &number, &boot) && (!newest.any || (int32_t)(number - newest.number) > 0)) newest.number = number, newest.boot = boot, newest.sector = s, newest.any = true;
	}
	if (!newest.any) return;
	/* The numbers follow each other round the ring, back from the newest one */
	for (int s = newest.sector; newest.before < last - first; newest.before++) {
		uint32_t number;
		uint16_t boot;
		s = s > first ? s - 1 : last;
		if (!head(s, &number, &boot) || number != newest.number - (uint32_t)newest.before - 1) break;
	}
	enum log_kind kind;
	const uint8_t *body;
	int bytes;
	newest.at = head_bytes;
	while (entry(sector(newest.sector), newest.at, &kind, &body, &bytes)) {
		if (kind == log_begin && bytes >= 6) newest.boot = (uint16_t)(body[4] | body[5] << 8);
		newest.at = after(newest.at, bytes);
	}
	/* What was being written when the power failed cannot be written over */
	if (!blank(newest.sector, newest.at)) newest.at = log_sector;
}

uint16_t log_boot(void) { return newest.boot; }

static bool add(enum log_kind kind, const void *body, int bytes)
{
	uint8_t e[entry_head + log_longest] = {(uint8_t)kind, (uint8_t)bytes};
	if (!newest.any || newest.at + entry_head + bytes > log_sector) {	/* the next sector */
		const int s = newest.any && newest.sector < last ? newest.sector + 1 : first;
		const uint32_t number = newest.any ? newest.number + 1 : 1;
		uint8_t h[head_bytes] = {(uint8_t)magic, (uint8_t)(magic >> 8), (uint8_t)(magic >> 16), (uint8_t)(magic >> 24),
					 (uint8_t)number, (uint8_t)(number >> 8), (uint8_t)(number >> 16), (uint8_t)(number >> 24), (uint8_t)newest.boot, (uint8_t)(newest.boot >> 8)};
		const uint16_t c = sum(h, 10, 0);
		h[10] = (uint8_t)c, h[11] = (uint8_t)(c >> 8);
		if (!blank(s, 0)) log_erase((uint32_t)s * log_sector);
		program((uint32_t)s * log_sector, h, sizeof(h));
		if (newest.any && newest.before < last - first) newest.before++;
		newest.any = true, newest.sector = s, newest.number = number, newest.at = head_bytes;
	}
	if (bytes) memcpy(e + entry_head, body, (size_t)bytes);
	const uint16_t c = sum(e + entry_head, bytes, sum(e, 2, 0x1d0f));
	e[2] = (uint8_t)c, e[3] = (uint8_t)(c >> 8);
	program((uint32_t)newest.sector * log_sector + (uint32_t)newest.at, e, entry_head + bytes);
	const bool good = !memcmp(sector(newest.sector) + newest.at, e, (size_t)(entry_head + bytes));
	newest.at = good ? after(newest.at, bytes) : log_sector;
	if (kind == log_begin && bytes >= 6) newest.boot = (uint16_t)(((const uint8_t *)body)[4] | ((const uint8_t *)body)[5] << 8);
	return good;
}

bool log_add(enum log_kind kind, const void *body, int bytes)
{
	if (bytes < 0 || bytes > log_longest) return false;
	return add(kind, body, bytes) || add(kind, body, bytes);	/* a worn-out place? Then in the next sector */
}

/* The sector that is so many after the oldest one; -1: none */
static int nth(int count)
{
	if (!newest.any || count > newest.before) return -1;
	const int s = newest.sector - (newest.before - count);
	return s < first ? s + last - first + 1 : s;
}

bool log_next(struct log_place *p, enum log_kind *kind, const uint8_t **body, int *bytes)
{
	for (int s; (s = nth(p->count)) >= 0; p->count++, p->at = 0) {
		if (!p->at) p->at = head_bytes;
		if (entry(sector(s), p->at, kind, body, bytes)) {
			p->at = after(p->at, *bytes);
			return true;
		}
	}
	return false;
}

int log_used(void) { return newest.any ? (newest.before + 1) * log_sector : 0; }

/* Everything becomes blank, also what is no longer part of the log: it tells where somebody was */
void log_clear(void)
{
	for (int s = first; s <= last; s++) if (!blank(s, 0)) log_erase((uint32_t)s * log_sector);
	const uint16_t boot = newest.boot;
	memset(&newest, 0, sizeof(newest));
	newest.boot = boot;
}

/* ---- the settings: magic, number, the settings, checksum ---- */
enum { settings_bytes = 8 + sizeof(struct log_settings) + 2 };
static int settings_at(uint32_t *number)
{
	int best = -1;
	for (int s = 0; s < settings_sectors; s++) {
		const uint8_t *b = sector(s);
		if (word(b) != settings_magic || sum(b, settings_bytes - 2, 0) != (b[settings_bytes - 2] | b[settings_bytes - 1] << 8)) continue;
		if (best < 0 || (int32_t)(word(b + 4) - *number) > 0) best = s, *number = word(b + 4);
	}
	return best;
}

void log_settings_get(struct log_settings *s)
{
	uint32_t number;
	const int at = settings_at(&number);
	memset(s, 0, sizeof(*s));
	if (at >= 0) memcpy(s, sector(at) + 8, sizeof(*s));
}

void log_settings_put(const struct log_settings *s)
{
	uint32_t number = 0;
	const int now = settings_at(&number), to = now == 0;
	uint8_t b[settings_bytes];
	number++;
	memcpy(b, &settings_magic, 4), memcpy(b + 4, &number, 4), memcpy(b + 8, s, sizeof(*s));
	const uint16_t c = sum(b, settings_bytes - 2, 0);
	b[settings_bytes - 2] = (uint8_t)c, b[settings_bytes - 1] = (uint8_t)(c >> 8);
	log_erase((uint32_t)to * log_sector);
	program((uint32_t)to * log_sector, b, settings_bytes);
}
