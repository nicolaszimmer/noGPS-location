/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "upload.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "log.h"
#include "logger.h"
#include "scan.h"

/* ---- the settings ---- */

static const uint32_t magic = 0x49463550;	/* P5FI */
static uint32_t sum(const uint8_t *b, int n) { uint32_t s = 1; while (n--) s = s * 31 + *b++; return s; }

bool wifi_settings_get(struct wifi_settings *w)
{
	uint32_t head[2];
	memcpy(head, wifi_flash, 8), memcpy(w, wifi_flash + 8, sizeof(*w));
	if (head[0] == magic && head[1] == sum(wifi_flash + 8, sizeof(*w))) return true;
	return memset(w, 0, sizeof(*w)), false;
}

void wifi_settings_put(const struct wifi_settings *w)
{
	uint8_t page[256];
	_Static_assert(8 + sizeof(*w) <= sizeof(page), "one page");
	wifi_erase();
	if (!w) return;
	memset(page, 0xff, sizeof(page));
	memcpy(page, &magic, 4), memcpy(page + 8, w, sizeof(*w));
	const uint32_t s = sum(page + 8, sizeof(*w));
	memcpy(page + 4, &s, 4);
	wifi_program(page);
}

static bool unhex(const char *hex, char *to, int most)
{
	int n = 0;
	for (; hex[0] && hex[1]; hex += 2, n++) {
		unsigned v;
		if (n >= most - 1 || sscanf(hex, "%2x", &v) != 1 || !v) return false;
		to[n] = (char)v;
	}
	return to[n] = 0, !*hex;
}

const char *wifi_obeys(char *words)
{
	static struct wifi_settings w;		/* what has been told so far */
	char line[200];
	char *next, *what = strtok_r(words, " ", &next), *word = what ? strtok_r(NULL, " ", &next) : NULL;
	if (!what) {
		struct wifi_settings is;
		const bool set = wifi_settings_get(&is);
		snprintf(line, sizeof(line), "{\"wifi\":%s,\"host\":\"%s\",\"every_min\":%u,\"waiting\":%d}", set ? "true" : "false", is.host, is.every_min, upload_waiting());
		return tell(line), NULL;
	}
	if (!strcmp(what, "off")) return wifi_settings_put(NULL), NULL;
	if (!strcmp(what, "save")) {
		const char *min = word ? strtok_r(NULL, " ", &next) : NULL;
		if (!word || strlen(word) != 2 || !w.ssid[0] || !w.host[0] || !w.key[0]) return "ssid, host and key first; then save, the country's two letters, minutes";
		strcpy(w.country, word), w.every_min = (uint16_t)(min ? atoi(min) : 0);
		wifi_settings_put(&w), memset(&w, 0, sizeof(w));
		return NULL;
	}
	if (!word) word = "";
	const bool ok = !strcmp(what, "ssid") ? unhex(word, w.ssid, sizeof(w.ssid)) : !strcmp(what, "password") ? unhex(word, w.password, sizeof(w.password)) :
		!strcmp(what, "host") ? unhex(word, w.host, sizeof(w.host)) : !strcmp(what, "key") ? unhex(word, w.key, sizeof(w.key)) : false;
	return ok ? NULL : "too long, or no such thing";
}

/* ---- when each start was, as pi5scan/logbook.py works it out ---- */

enum { most_starts = 48, most_names = 64, at_once = 40, longest = 4000 };	/* longest: an observation of 28 cells, as text */
struct start { uint16_t boot; bool told; uint32_t zero, last, early, late; };	/* zero: the time at its second 0; else between early and late, 0: unknown */
struct who { uint16_t carrier, pci; struct log_name is; };
static struct table { struct start start[most_starts]; struct who who[most_names]; struct log_observation o; } *T;
static int starts, whos;
static struct log_sent last;		/* up to where the server has it; boot 0: nothing */

static struct start *start_of(uint16_t boot)
{
	if (starts && T->start[starts - 1].boot == boot) return &T->start[starts - 1];
	if (starts == most_starts) memmove(T->start, T->start + 1, sizeof(T->start[0]) * --starts);
	T->start[starts] = (struct start){.boot = boot};
	return &T->start[starts++];
}

static bool is_last(const struct log_observation *o) { return o->boot == last.upto_boot && o->seconds == last.upto_seconds; }

/* Goes through the whole log. Returns how many observations are still to be sent; after: from the one on that was sent last, false: from the first */
static int look_through(bool *after)
{
	struct log_place p = {0};
	enum log_kind kind;
	const uint8_t *body;
	int bytes, all = 0, since = -1;
	last = (struct log_sent){0}, starts = 0;
	while (log_next(&p, &kind, &body, &bytes)) if (kind == log_handed && bytes >= (int)sizeof(last)) memcpy(&last, body, sizeof(last));
	p = (struct log_place){0};
	while (log_next(&p, &kind, &body, &bytes)) {
		struct log_when w;
		if (bytes < 6) continue;
		memcpy(&w.seconds, body, 4), memcpy(&w.boot, body + 4, 2);
		if (T) {
			struct start *s = start_of(w.boot);
			s->last = w.seconds;
			if (kind == log_clock) { uint32_t unix_s; memcpy(&unix_s, body + 8, 4); s->told = true, s->zero = unix_s - w.seconds; }
		}
		if (kind != log_seen) continue;
		if (since >= 0) since++;
		if (last.boot && w.boot == last.upto_boot && w.seconds == last.upto_seconds) since = 0;
		all++;
	}
	*after = since >= 0;
	if (!T) return since >= 0 ? since : all;
	for (int k = 0; k < starts; k++) {
		struct start *const s = &T->start[k], *const b = s - 1;
		s->early = s->told ? s->zero : k && b->early ? b->early + b->last : 0;
	}
	for (int k = starts - 1; k >= 0; k--) {
		struct start *const s = &T->start[k], *const n = s + 1;
		s->late = s->told ? s->zero : k + 1 < starts && n->late ? n->late - s->last : 0;
	}
	return since >= 0 ? since : all;
}

int upload_waiting(void) { bool after; T = NULL; return look_through(&after); }

/* ---- an observation as text ---- */

static int half(char *to, int size, int v) { return snprintf(to, (size_t)size, "%s%d.%d", v < 0 ? "-" : "", abs(v) / 2, abs(v) % 2 * 5); }
static int moment(char *to, int size, uint32_t zero, uint32_t seconds) { return zero ? snprintf(to, (size_t)size, "%lu", (unsigned long)(zero + seconds)) : snprintf(to, (size_t)size, "null"); }

static const struct log_name *name_of(uint16_t carrier, uint16_t pci)
{
	for (int k = 0; k < whos; k++) if (T->who[k].carrier == carrier && T->who[k].pci == pci) return &T->who[k].is;
	return NULL;
}
static void learn_name(const struct log_name *n)
{
	int k = 0;
	while (k < whos && (T->who[k].carrier != n->carrier || T->who[k].pci != n->pci)) k++;
	if (k == most_names) memmove(T->who, T->who + 1, sizeof(T->who[0]) * --k);
	else if (k == whos) whos++;
	T->who[k] = (struct who){n->carrier, n->pci, *n};
}

static int write_observation(char *to, int size, const struct log_observation *o)
{
	const struct start *s = T->start;
	while (s < T->start + starts - 1 && s->boot != o->boot) s++;
	int n = snprintf(to, (size_t)size, "{\"start\":%u,\"seconds\":%lu,\"took_s\":%u.%u,\"timestamp\":", o->boot, (unsigned long)o->seconds, o->took / 10, o->took % 10);
	n += moment(to + n, size - n, s->early, o->seconds);
	n += snprintf(to + n, (size_t)(size - n), ",\"timestamp_latest\":");
	n += moment(to + n, size - n, s->late, o->seconds);
	if (o->mv) n += snprintf(to + n, (size_t)(size - n), ",\"battery_mv\":%u,\"battery_ma\":%s%d.%d", o->mv, o->tenth_ma < 0 ? "-" : "", abs(o->tenth_ma) / 10, abs(o->tenth_ma) % 10);
	n += snprintf(to + n, (size_t)(size - n), "%s%s,\"cells\":[", o->moved & log_moved ? ",\"moved\":true" : "", o->moved & log_brief ? ",\"brief\":true" : "");
	for (int k = 0; k < o->cells; k++) {
		const struct log_cell *c = &o->cell[k];
		const uint16_t pci = c->pci & 0x1ff;
		n += snprintf(to + n, (size_t)(size - n), "%s{\"earfcn\":%d,\"pci\":%u", k ? "," : "", 2750 + c->carrier - 26200, pci);
		if (c->pci & cell_missing) n += snprintf(to + n, (size_t)(size - n), ",\"missing\":true");
		else {
			n += snprintf(to + n, (size_t)(size - n), ",\"snr\":"), n += half(to + n, size - n, c->snr);
			const struct log_name *w = c->pci & cell_named ? name_of(c->carrier, pci) : NULL;
			if (!(c->pci & cell_apart)) n += snprintf(to + n, (size_t)(size - n), ",\"after_us\":%u.%u", c->after / 10, c->after % 10);
			if (c->pci & cell_unconfirmed) n += snprintf(to + n, (size_t)(size - n), ",\"unconfirmed\":true");
			if (w) n += snprintf(to + n, (size_t)(size - n), ",\"plmn\":\"%03u-%0*u\",\"tac\":%u,\"cell_id\":%lu", w->mcc, w->mnc_digits, w->mnc, w->tac, (unsigned long)w->cell_id);
		}
		n += snprintf(to + n, (size_t)(size - n), "}");
	}
	return n + snprintf(to + n, (size_t)(size - n), "]}");
}

/* ---- HTTP ---- */

static const struct upload_link *L;

/* Sat, 26 Dec 2026 22:26:06 GMT */
static uint32_t time_of(const char *s)
{
	static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
	int day, year, h, m, sec;
	char month[4] = {0};
	if (sscanf(s, " %*3s, %d %3s %d %d:%d:%d", &day, month, &year, &h, &m, &sec) != 6 || strlen(month) != 3) return 0;
	const char *at = strstr(months, month);
	if (!at || year < 2026 || year > 2099) return 0;
	const int mon = (int)(at - months) / 3 + 1, y = year - (mon <= 2), era_day = (153 * (mon + (mon > 2 ? -3 : 9)) + 2) / 5 + day - 1;
	const uint32_t days = (uint32_t)(365 * y + y / 4 - y / 100 + y / 400 + era_day - 719468);	/* since 1970 */
	return days * 86400u + (uint32_t)(3600 * h + 60 * m + sec);
}

/* A line of the head begins with this name, in whatever case: what follows */
static const char *field(const char *head, const char *name)
{
	const size_t n = strlen(name);
	for (const char *l = strstr(head, "\r\n"); l; l = strstr(l, "\r\n")) {
		l += 2;
		size_t k = 0;
		while (k < n && (l[k] | 32) == name[k]) k++;
		if (k == n && l[n] == ':') return l + n + 1;
	}
	return NULL;
}

/* The answer's status, 0: none came; its head stays in room. body: there is one, which is read and forgotten */
static int answer(char *room, int size, bool body)
{
	int n = 0;
	char *end = NULL;
	while (!end) {
		if (n >= size - 1) return 0;
		const int got = L->receive(room + n, size - 1 - n);
		if (got <= 0) return 0;
		n += got, room[n] = 0, end = strstr(room, "\r\n\r\n");
	}
	int status = 0;
	if (sscanf(room, "HTTP/1.%*d %d", &status) != 1) return 0;
	if (!body) return end[4] = 0, status;
	char *rest = end + 4;
	int have = n - (int)(rest - room);
	const char *length = field(room, "content-length"), *coded = field(room, "transfer-encoding");
	if (length) {
		for (int left = atoi(length) - have; left > 0;) {
			const int got = L->receive(rest, left < size - 1 - (int)(rest - room) ? left : size - 1 - (int)(rest - room));
			if (got <= 0) return 0;
			left -= got;
		}
	} else if (coded) {		/* in pieces, the last one empty. These answers are short: they fit */
		while (!strstr(rest - 2, "\r\n0\r\n\r\n") && !(have >= 5 && !memcmp(rest, "0\r\n\r\n", 5))) {
			if (n >= size - 1) return 0;
			const int got = L->receive(room + n, size - 1 - n);
			if (got <= 0) return 0;
			n += got, have += got, room[n] = 0;
		}
	}
	return end[2] = 0, status;
}

static bool send_batch(const struct wifi_settings *w, char *body, int n, char *head, int size, int *status)
{
	n += snprintf(body + n, 8, "]}");
	int h = snprintf(head, (size_t)size, "POST /api/observations HTTP/1.1\r\nHost: %s\r\nAuthorization: Bearer %s\r\nContent-Type: application/json\r\nUser-Agent: pi5-lte-scan\r\n"
			 "Content-Length: %d\r\n\r\n", w->host, w->key, n);
	if (h >= size || !L->send(head, h) || !L->send(body, n)) return *status = 0, false;
	return (*status = answer(head, size, true)) == 200;
}

const char *upload_log(const struct wifi_settings *w, const char *name, const struct upload_link *link, uint32_t (*seconds)(void), char *room, int bytes, int *sent)
{
	enum { head_bytes = 2048 };
	static char said[40];
	*sent = 0, L = link, whos = 0;
	if (bytes < (int)sizeof(*T) + head_bytes + 2 * longest) return "too little memory";
	T = (struct table *)(void *)room, memset(T, 0, sizeof(*T));
	struct log_observation *const o = &T->o;
	char *const head = room + sizeof(*T), *const body = head + head_bytes;
	const int size = bytes - (int)sizeof(*T) - head_bytes;
	const char *e = L->open(w->host);
	if (e) return T = NULL, L->close(), e;
	/* The time first: with it all of this start can be dated. HEAD: only the answer's head */
	int status = 0, n = snprintf(head, head_bytes, "HEAD /login HTTP/1.1\r\nHost: %s\r\nUser-Agent: pi5-lte-scan\r\n\r\n", w->host), many = 0;
	if (!L->send(head, n) || !(status = answer(head, head_bytes, false))) e = "wifi: the server does not answer";
	const char *date = e ? NULL : field(head, "date");
	const uint32_t unix_s = date ? time_of(date) : 0;
	if (unix_s) logger_clock(seconds(), unix_s);
	bool after = false, ok = !e;
	if (ok) look_through(&after);
	struct log_place p = {0};
	enum log_kind kind;
	const uint8_t *entry;
	int length;
	struct log_when upto = {0};
	for (bool more = true; ok && more;) {
		more = log_next(&p, &kind, &entry, &length);
		if (more && kind == log_named && length >= (int)sizeof(struct log_name)) { struct log_name l; memcpy(&l, entry, sizeof(l)); learn_name(&l); }
		if (more && (kind != log_seen || length > (int)sizeof(*o))) continue;
		if (more) {
			memcpy(o, entry, (size_t)length);
			if (after) { after = !is_last(o); continue; }		/* the server has these */
			if (!many) n = snprintf(body, (size_t)size, "{\"device\":\"%s\",\"observations\":[", name);
			else body[n++] = ',';
			n += write_observation(body + n, size - n, o), many++, upto = (struct log_when){o->seconds, o->boot};
			if (many < at_once && n + longest < size) continue;
		}
		if (!many) continue;
		ok = send_batch(w, body, n, head, head_bytes, &status);
		if (ok) *sent += many, many = 0, logger_sent(seconds(), upto.boot, upto.seconds);
	}
	L->close(), T = NULL;
	if (!e && !ok) snprintf(said, sizeof(said), status ? "wifi: the server refuses: %d" : "wifi: the server does not answer", status), e = said;
	return e;
}
