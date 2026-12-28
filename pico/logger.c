/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "logger.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "battery.h"
#include "radio.h"
#include "round.h"
#include "upload.h"

enum { version = 1, whole_band_ms = 400000, least_ms = 5000, most_begin = 16 };
static uint16_t boot;
static void remember_names(uint32_t now);

void logger_begin(uint32_t seconds, uint16_t number, enum log_reason why)
{
	const struct { uint32_t seconds; uint16_t boot; uint8_t why, version; } b = {seconds, number, (uint8_t)why, version};
	boot = number;
	if (why == by_returning) remember_names(seconds);
	else log_add(log_begin, &b, sizeof(b));
}

void logger_clock(uint32_t seconds, uint32_t unix_s)
{
	const struct { uint32_t seconds; uint16_t boot, none; uint32_t unix_s; } b = {seconds, boot, 0, unix_s};
	log_add(log_clock, &b, sizeof(b));
}

/* Where to begin after a start, when nothing is remembered: the carriers of the newest observation, then those of the settings */
static int begin_with(const struct log_settings *s, int khz[most_begin])
{
	struct log_place p = {0};
	enum log_kind kind;
	const uint8_t *body;
	int bytes, n = 0;
	struct log_observation o;
	memset(&o, 0, sizeof(o));
	while (!round_remembers() && log_next(&p, &kind, &body, &bytes)) if (kind == log_seen && bytes <= (int)sizeof(o)) {
		struct log_observation next;
		memcpy(&next, body, (size_t)bytes);
		if (next.cells) o = next;
	}
	for (int k = 0; k < o.cells + s->carriers && n < most_begin; k++) {
		const int f = 100 * (k < o.cells ? o.cell[k].carrier : s->carrier[k - o.cells]);
		bool again = false;
		for (int j = 0; j < n; j++) again |= khz[j] == f;
		if (!again) khz[n++] = f;
	}
	return n;
}

void logger_sent(uint32_t seconds, uint16_t upto_boot, uint32_t upto_seconds)
{
	const struct log_sent s = {seconds, boot, upto_boot, upto_seconds};
	log_add(log_handed, &s, sizeof(s));
}

void logger_trouble(const char *what, uint32_t seconds)
{
	struct { uint32_t seconds; uint16_t boot; char text[42]; } t = {seconds, boot, {0}};
	if (!what || !strcmp(what, "stopped")) return;
	strncpy(t.text, what, sizeof(t.text) - 1);
	log_add(log_trouble, &t, 6 + (int)strlen(t.text));
}

/* ---- which cells they are ---- */

/* A cell's number says little about which one it is, its message says all; but that takes seconds. So it is read once and remembered as long as the cell is
 * heard again and again. After a break the same number may be another cell's. */
enum { most_names = 48, forget_s = 1800, reads_ms = 45000, seldom = 6 };
static struct name { uint16_t carrier, pci; uint32_t heard_s; uint8_t failed, wait; bool known; } names[most_names];

/* After an upload, which has taken all of the memory: what the log says of this start. A name counts from when its cell was last heard under it. */
static void remember_names(uint32_t now)
{
	struct log_place p = {0};
	enum log_kind kind;
	const uint8_t *body;
	int bytes, n = 0;
	memset(names, 0, sizeof(names));
	while (log_next(&p, &kind, &body, &bytes)) {
		struct log_name l;
		static struct log_observation o;
		if (kind == log_named && bytes >= (int)sizeof(l)) {
			memcpy(&l, body, sizeof(l));
			if (l.boot != boot) continue;
			int k = 0;
			while (k < n && (names[k].carrier != l.carrier || names[k].pci != l.pci)) k++;
			if (k == most_names) k = 0;		/* so many that it does not matter which */
			else if (k == n) n++;
			names[k] = (struct name){.carrier = l.carrier, .pci = l.pci, .heard_s = l.seconds, .known = true};
		} else if (kind == log_seen && bytes <= (int)sizeof(o)) {
			memcpy(&o, body, (size_t)bytes);
			if (o.boot != boot) continue;
			for (int k = 0; k < o.cells; k++) if (o.cell[k].pci & cell_named)
				for (int j = 0; j < n; j++) if (names[j].carrier == o.cell[k].carrier && names[j].pci == (o.cell[k].pci & 0x1ff)) names[j].heard_s = o.seconds;
		}
	}
	for (int k = 0; k < n; k++) if (now - names[k].heard_s > forget_s) names[k].known = false;
}

static struct name *name_of(const struct round_cell *c, uint32_t now)
{
	struct name *oldest = names;
	for (struct name *n = names; n < names + most_names; n++) {
		if (n->carrier == c->khz / 100 && n->pci == c->pci) {
			if (now - n->heard_s > forget_s) n->known = false, n->failed = n->wait = 0;
			return n->heard_s = now, n;
		}
		if (n->heard_s < oldest->heard_s || !n->carrier) oldest = n;
		if (!n->carrier) break;
	}
	*oldest = (struct name){.carrier = (uint16_t)(c->khz / 100), .pci = (uint16_t)c->pci, .heard_s = now};
	return oldest;
}

/* Reads the messages of cells whose names are not known, the strongest first, as long as there is time. One that could not be read has to wait longer
 * each time. */
static const char *read_names(const struct round_cell *c, int heard, uint32_t (*seconds)(void))
{
	const uint32_t since = clock_us();
	if (round_moved()) memset(names, 0, sizeof(names));
	for (; heard--; c++) {
		if (c->missing || c->unconfirmed) continue;
		struct name *n = name_of(c, seconds());
		if (n->known || (n->wait && n->wait--) || clock_us() - since > 1000 * reads_ms) continue;
		enum ident_state state;
		const char *e = round_read(c->khz, c->pci, &state);
		if (e) return e;
		if (state != ident_done) {
			n->wait = (uint8_t)((1 << n->failed) - 1), n->failed += n->failed < seldom;
			continue;
		}
		const struct ident *i = ident_result();
		const struct log_name l = {.seconds = seconds(), .boot = boot, .carrier = n->carrier, .pci = n->pci,
					   .mcc = (uint16_t)i->mcc, .mnc = (uint16_t)i->mnc, .mnc_digits = (uint8_t)i->mnc_digits,
					   .band = (uint8_t)i->band, .cell_id = i->cell_id, .tac = (uint16_t)i->tac, .prb = (uint8_t)i->prb, .ports = (uint8_t)i->ports};
		n->known = log_add(log_named, &l, sizeof(l)), n->failed = 0;
	}
	return NULL;
}

static bool is_named(const struct round_cell *c)
{
	for (const struct name *n = names; n < names + most_names; n++) if (n->carrier == c->khz / 100 && n->pci == c->pci) return n->known;
	return false;
}

/* A short look has found the same place: so the names that were true at the last full observation still are */
static void keep_names(uint32_t since, uint32_t now)
{
	for (struct name *n = names; n < names + most_names; n++) if (n->carrier && n->heard_s >= since) n->heard_s = now;
}

/* Has everything been found out that can be? One name at least, and the others are known or have been tried twice. Those with a name are what a short look is for:
 * they tell the place. */
static bool is_settled(const struct round_cell *c, int heard)
{
	bool one = false;
	round_unmark();
	for (; heard--; c++) {
		if (c->missing || c->unconfirmed) continue;
		const struct name *n = names;
		while (n < names + most_names && (n->carrier != c->khz / 100 || n->pci != c->pci)) n++;
		if (n == names + most_names || (!n->known && n->failed < 2)) return false;
		if (n->known) one = true, round_mark(c->khz, c->pci);
	}
	return one;
}

static int clip(float v, int least, int most_) { return v < (float)least ? least : v > (float)most_ ? most_ : (int)(v + (v < 0 ? -0.5f : 0.5f)); }

void logger_rested(uint32_t seconds, uint32_t slept_s, int mv, int tenth_ma)
{
	const struct log_rest r = {.seconds = seconds, .boot = boot, .mv = (uint16_t)mv, .tenth_ma = (int16_t)clip((float)tenth_ma, -32768, 32767), .slept = (uint16_t)clip((float)slept_s, 0, 65535)};
	log_add(log_rested, &r, sizeof(r));
}

const char *logger_observe(const struct scan_data *data, const struct log_settings *s, uint32_t (*seconds)(void))
{
	static struct log_observation o;
	static int khz[most_begin];
	static uint32_t full_at;		/* the last time that it was more than a short look; settled: and nothing was left to find out */
	static bool settled;
	const uint32_t since = clock_us();
	bool brief = settled && s->full_min && seconds() - full_at + s->every_s / 2 < 60u * s->full_min;
	o = (struct log_observation){.seconds = seconds(), .boot = boot};
	const int n = begin_with(s, khz);
	/* Nothing to begin with: through the whole band, but only once; where there is no cell, that would empty the battery */
	static bool been_through;
	const bool nothing = !n && !round_remembers();
	const int discover_ms = !nothing ? (int)s->discover_ms : !been_through ? whole_band_ms : s->discover_ms > least_ms ? (int)s->discover_ms : least_ms;
	battery_begin();
	const char *e = scan_start(data);
	if (!e) e = round_go(discover_ms, khz, n, &brief);
	if (!e && nothing) been_through = true;
	const struct round_cell *c;
	const int heard = round_result(&c);
	if (!e && brief) keep_names(full_at, seconds());
	else if (!e) {
		full_at = seconds();
		logger_trouble(read_names(c, heard, seconds), seconds());		/* what was heard stays, whatever happens here */
		settled = is_settled(c, heard);
	}
	scan_stop();
	int mv = 0, tenth_ma = 0;
	if (!battery_end(&mv, &tenth_ma)) mv = tenth_ma = 0;
	o.mv = (uint16_t)mv, o.tenth_ma = (int16_t)clip((float)tenth_ma, -32768, 32767);
	if (e) return logger_trouble(e, o.seconds), e;
	for (int k = 0; k < heard && o.cells < most_logged; k++, c++)
		o.cell[o.cells++] = (struct log_cell){.carrier = (uint16_t)(c->khz / 100),
			.pci = (uint16_t)(c->pci | (c->missing ? cell_missing : 0) | (c->unconfirmed ? cell_unconfirmed : 0) | (c->clear ? cell_clear : 0) |
					  (c->after_us < 0 ? cell_apart : 0) | (!c->missing && is_named(c) ? cell_named : 0)),
			.snr = (int8_t)(c->missing ? 0 : clip(2 * c->snr_db, -128, 127)), .level = (uint8_t)(c->missing ? 0 : clip(c->level_db, 0, 255)),
			.after = (uint16_t)(c->after_us < 0 ? 0 : clip(10 * c->after_us, 0, 49999))};
	o.took = (uint16_t)clip((float)((clock_us() - since) / 100000), 0, 65535), o.moved = (uint8_t)((round_moved() ? log_moved : 0) | (brief ? log_brief : 0)), o.discovered = (uint16_t)round_band();
	log_add(log_seen, &o, (int)(sizeof(o) - sizeof(o.cell) + o.cells * sizeof(o.cell[0])));
	return NULL;
}

/* ---- what somebody at the port may ask ---- */
static const char *settings(char *words)
{
	struct log_settings s;
	char *next, *word = strtok_r(words, " ", &next);
	memset(&s, 0, sizeof(s));
	s.every_s = word ? (uint32_t)strtoul(word, NULL, 10) : 0;
	if (s.every_s && (s.every_s < 30 || s.every_s > 86400)) return "30 seconds to a day";
	const char *full = word ? strchr(word, '/') : NULL;
	if (full) s.full_min = (uint16_t)strtoul(full + 1, NULL, 10);
	if (word && (word = strtok_r(NULL, " ", &next))) s.discover_ms = (uint32_t)strtoul(word, NULL, 10);
	if (word && (word = strtok_r(NULL, " ", &next))) strncpy(s.name, word, sizeof(s.name) - 1);
	while (word && s.carriers < 12 && (word = strtok_r(NULL, " ", &next))) s.carrier[s.carriers++] = (uint16_t)(strtoul(word, NULL, 10) / 100);
	log_settings_put(&s);
	return NULL;
}

bool logger_obeys(const char *what, char *words, uint32_t seconds, const char **wrong)
{
	static char line[2 * log_longest + 32];
	static char none[1];
	*wrong = NULL;
	if (!words) words = none;
	if (!strcmp(what, "every")) *wrong = settings(words);
	else if (!strcmp(what, "clear")) log_clear(), logger_begin(seconds, boot, by_clearing);
	else if (!strcmp(what, "time")) {
		const uint32_t unix_s = (uint32_t)strtoul(words, NULL, 10);
		if (unix_s > 1700000000) logger_clock(seconds, unix_s);
		else *wrong = "seconds since 1970";
	} else if (!strcmp(what, "status")) {
		struct log_settings s;
		log_settings_get(&s);
		int n = snprintf(line, sizeof(line), "{\"every_s\":%lu,\"full_min\":%u,\"discover_ms\":%lu,\"name\":\"%s\",\"khz\":[", (unsigned long)s.every_s, s.full_min, (unsigned long)s.discover_ms, s.name);
		for (int k = 0; k < s.carriers; k++) n += snprintf(line + n, sizeof(line) - (size_t)n, "%s%d", k ? "," : "", 100 * s.carrier[k]);
		snprintf(line + n, sizeof(line) - (size_t)n, "],\"boot\":%u,\"seconds\":%lu,\"used\":%d,\"room\":%d}", boot, (unsigned long)seconds, log_used(),
			 (log_sectors - settings_sectors) * log_sector);
		tell(line);
	} else if (!strcmp(what, "wifi")) *wrong = wifi_obeys(words);
	else if (!strcmp(what, "battery")) {
		int mv, tenth_ma;
		battery_begin();
		rest_ms(1800);
		if (battery_end(&mv, &tenth_ma)) {
			snprintf(line, sizeof(line), "{\"battery_mv\":%d,\"battery_ma\":%.1f}", mv, tenth_ma / 10.0);
			tell(line);
		}
	} else if (!strcmp(what, "log")) {
		struct log_place p = {0};
		enum log_kind kind;
		const uint8_t *body;
		int bytes;
		while (go_on() && log_next(&p, &kind, &body, &bytes)) {
			int n = snprintf(line, sizeof(line), "{\"kind\":%d,\"hex\":\"", kind);
			for (int k = 0; k < bytes; k++) n += sprintf(line + n, "%02x", body[k]);
			strcpy(line + n, "\"}");
			tell(line);
		}
	} else return false;
	return true;
}
