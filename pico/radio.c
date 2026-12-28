/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "radio.h"

#include <stdio.h>
#include <string.h>

#include "bus.h"

enum { watermark = 0x10008, clocks = 0x1000e, pulls = 0x1000f, wake = 0x1001e, stay_awake = 0x1001f };	/* registers of the way inside */
enum { arm = 0x18103000, ram = 0x18104000, ram_size = 512 * 1024 };	/* wrappers of the processor's and the memory's core */
enum { up = 2, passive_scan = 49, get_var = 262, set_var = 263 };	/* the firmware's commands */
enum { room = 1400, headers = 28 };		/* bytes for a command's data; before them */
enum { collect = 48 };		/* bytes of its request */

static uint8_t sequence;
static uint16_t number;
static uint32_t row_at;		/* where the firmware has the channel that is lent; 0: none is */
static char trouble[80];

/* ---- memory and registers inside ---- */

static uint32_t word_at(uint32_t address) { return inside_read(address, 4), buffer[pad]; }
static void set_word(uint32_t address, uint32_t value) { buffer[1] = value, inside_write(address, 4); }

static void write_all(uint32_t address, const uint8_t *from, uint32_t bytes)
{
	for (uint32_t n; bytes; address += n, from += n, bytes -= n) {
		n = chunk - address % chunk < bytes ? chunk - address % chunk : bytes;
		buffer[n / 4 + 1] = 0;		/* the last word may not be full */
		memcpy(buffer + 1, from, n), inside_write(address, (n + 3) & ~3u);
	}
}

static bool holds(uint32_t address, const uint8_t *what, uint32_t bytes)
{
	for (uint32_t n; bytes; address += n, what += n, bytes -= n) {
		n = chunk - address % chunk < bytes ? chunk - address % chunk : bytes;
		inside_read(address, (n + 3) & ~3u);
		if (memcmp(buffer + pad, what, n)) return false;
	}
	return true;
}

static bool until(unsigned function, uint32_t address, unsigned bytes, uint32_t bit) { return wait_for(function, address, bytes, bit, 2000000); }

/* Takes a core out of its reset */
static void run_core(uint32_t core)
{
	static const uint16_t steps[3][2] = {{0x408, 3}, {0x800, 0}, {0x408, 1}};
	for (int i = 0; i < 3; i++) set_word(core + steps[i][0], steps[i][1]), (void)word_at(core + steps[i][0]), rest_ms(1);
}

static const char *start_firmware(const struct radio_files *f)
{
	if (chip_on(true) != ok) return "the Wi-Fi chip does not answer";
	sequence = 0, number = 0, row_at = 0;
	put(inside, clocks, 1, 0x08);		/* the crystal's clock, please */
	if (!until(inside, clocks, 1, 0x40)) return "the chip's crystal does not start";
	put(inside, clocks, 1, 0);
	if (!(word_at(arm + 0x800) & 1) || !(word_at(ram + 0x800) & 1)) return "the chip's processor already runs";
	run_core(ram);
	set_word(0x18004010, 3), set_word(0x18004044, 0);		/* the upper memory where it belongs */
	write_all(0, f->firmware, f->firmware_bytes);
	write_all(ram_size - 4 - f->settings_bytes, f->settings, f->settings_bytes);
	const uint32_t words = f->settings_bytes / 4;
	set_word(ram_size - 4, (~words & 0xffff) << 16 | words);
	if (!holds(0, f->firmware, f->firmware_bytes)) return "the chip's memory does not hold what was sent";
	run_core(arm);
	if (!until(inside, clocks, 1, 0x80)) return "the chip's fast clock does not start";
	set_word(0x18002024, 0xf0);		/* the chip's notes to us */
	put(inside, watermark, 1, 32);
	if (!until(bus, bus_status, 4, 0x20)) return "the chip's firmware does not start";
	put(inside, wake, 1, (get(inside, wake, 1) & 0xff) | 2);
	put(inside, clocks, 1, 2);		/* keep the fast clock */
	put(inside, stay_awake, 1, (get(inside, stay_awake, 1) & 0xff) | 1);
	put(inside, pulls, 1, 0);
	put(bus, bus_interrupt, 2, get(bus, bus_interrupt, 2) & 0xffff);
	return NULL;
}

/* ---- commands ---- */

static uint8_t *payload(void) { return (uint8_t *)(buffer + 1) + headers; }

/* The data stand in payload() */
static const char *send_command(uint32_t command, bool set, uint32_t bytes)
{
	uint8_t *p = (uint8_t *)(buffer + 1);
	const uint16_t length = (uint16_t)(headers + bytes), check = (uint16_t)~length;
	const uint32_t flags = (uint32_t)++number << 16 | (set ? 2 : 0), none = 0;
	memset(p, 0, 12);
	memcpy(p, &length, 2), memcpy(p + 2, &check, 2), p[4] = sequence++, p[7] = 12;
	memcpy(p + 12, &command, 4), memcpy(p + 16, &bytes, 4), memcpy(p + 20, &flags, 4), memcpy(p + 24, &none, 4);
	return packet_send(length) == ok ? NULL : "the chip takes no command";
}

/* The answer's data: bytes of them at least */
static const char *take_answer(const uint8_t **data, uint32_t bytes)
{
	for (const uint32_t since = clock_us(); clock_us() - since < 3000000;) {
		unsigned size = 0;
		const int e = packet_get(2000000, &size);
		if (e == bad_packet) continue;
		if (e != ok) break;
		const uint8_t *p = (const uint8_t *)buffer;
		uint16_t length, check;
		uint32_t flags;
		int32_t status;
		if (size < 12) continue;
		memcpy(&length, p, 2), memcpy(&check, p + 2, 2);
		if ((length ^ check) != 0xffff || p[5] & 15 || length < p[7] + 16 || length > size) continue;	/* events and the like */
		memcpy(&flags, p + p[7] + 8, 4), memcpy(&status, p + p[7] + 12, 4);
		if (flags >> 16 != number) continue;
		if (status || flags & 1) return snprintf(trouble, sizeof(trouble), "the firmware refuses: error %ld", (long)status), trouble;
		if (length < p[7] + 16 + bytes) return "the firmware's answer is too short";
		*data = p + p[7] + 16;
		return NULL;
	}
	return "the firmware does not answer";
}

static const char *number_to(uint32_t command, uint32_t value)
{
	const uint8_t *d;
	memcpy(payload(), &value, 4);
	const char *e = send_command(command, true, 4);
	return e ? e : take_answer(&d, 0);
}

/* name: with what follows the 0 at its end, that many bytes together */
static const char *variable(const char *name, const void *value, uint32_t bytes)
{
	const uint8_t *d;
	const uint32_t n = (uint32_t)strlen(name) + 1;
	memcpy(payload(), name, n), memcpy(payload() + n, value, bytes);
	const char *e = send_command(set_var, true, n + bytes);
	return e ? e : take_answer(&d, 0);
}

static const char *set(const char *name, uint32_t value) { return variable(name, &value, 4); }

static const char *ask(const char *name, uint32_t bytes, const uint8_t **answer)
{
	memset(payload(), 0, bytes), strcpy((char *)payload(), name);
	const char *e = send_command(get_var, false, bytes);
	return e ? e : take_answer(answer, 4);
}

/* The table of channels by country, which this firmware lacks */
static const char *load_channels(const uint8_t *table, uint32_t bytes)
{
	const uint8_t *d;
	for (uint32_t at = 0, n; at < bytes; at += n) {
		n = bytes - at < 1024 ? bytes - at : 1024;
		const uint16_t head[2] = {(uint16_t)(1 << 12 | (at ? 0 : 2) | (at + n < bytes ? 0 : 4)), 2};	/* first, last */
		const uint32_t rest[2] = {n, 0}, all = (8 + 12 + n + 7) & ~7u;
		uint8_t *p = payload();
		memset(p, 0, all), memcpy(p, "clmload", 8), memcpy(p + 8, head, 4), memcpy(p + 12, rest, 8), memcpy(p + 20, table + at, n);
		const char *e = send_command(set_var, true, all);
		if (e || (e = take_answer(&d, 0))) return e;
	}
	const char *e = ask("clmload_status", 64, &d);
	if (!e && (d[0] | d[1] | d[2] | d[3])) return "the chip does not take the table of channels";
	return e;
}

static const char *channel_1(const char *country)
{
	char c[12] = {0};
	const int32_t newest = -1;
	memcpy(c, country, 2), memcpy(c + 4, &newest, 4), memcpy(c + 8, country, 2);
	const char *e = variable("country", c, 12);
	if (e || (e = number_to(up, 0))) return e;
	rest_ms(200);
	return radio_tune(1);
}

const char *radio_start(const struct radio_files *f)
{
	const uint8_t *d;
	const char *e = start_firmware(f);
	if (e) return e;
	if ((e = ask("ver", 512, &d))) return e;
	char version[200] = {0};
	memcpy(version, d, sizeof(version) - 1);
	if (!strstr(version, "WLTEST") || !strstr(version, "7.95.88")) return "the chip runs another firmware";
	if ((e = load_channels(f->channels, f->channels_bytes)) || (e = number_to(passive_scan, 1)) || (e = set("mpc", 0))) return e;
	if ((e = channel_1("XX")) && (e = channel_1("US"))) return e;		/* XX: the world */
	return set("phy_watchdog", 0);
}

const char *radio_tune(int channel)
{
	const uint8_t *d;
	const char *e = set("chanspec", 0x1000u | (uint32_t)channel);
	if (e || (e = ask("chanspec", 64, &d))) return e;
	if ((d[0] | d[1] << 8) != (0x1000 | channel)) return "the chip is on another channel";
	if (channel == 1) return NULL;
	/* No search for Wi-Fi, no automatic gain. At once: the chip takes some of LTE for the begin of a Wi-Fi packet and must not wait for its end. */
	e = set("phy_deaf", 1);
	rest_ms(50);
	return e;
}

/* ---- recordings: the firmware's sample_collect with the code of firmware-src/bcm43430.c ---- */

enum { samples = 0, memory = 1, narrow = 4, times = 0x15398 };	/* what to answer with; where the last recording's begin and end are (pi5scan/cyw43439.py) */

/* bytes: of the answer. what_of: the turn of the carrier, or an address */
static const char *send_request(uint32_t begin_us, uint32_t count, uint8_t what, uint32_t what_of, int less, uint32_t bytes)
{
	enum { name = 15 };			/* "sample_collect" */
	const uint32_t size = bytes + 4 < name + collect ? name + collect : (bytes + 7) & ~3u;
	uint8_t request[collect] = {0};
	const uint16_t version = 2, length = collect, patience = 5000, words = (uint16_t)((bytes + 3) / 4);
	memcpy(request + 4, &begin_us, 4), memcpy(request + 8, &version, 2), memcpy(request + 10, &length, 2), request[12] = what;
	memcpy(request + 14, &patience, 2), memcpy(request + 20, &count, 4), memcpy(request + 24, &what_of, 4);
	request[31] = (uint8_t)less, request[34] = 2, request[35] = 3;		/* the received signal, 13 bits each for I and Q, every second sample */
	memcpy(request + 36, &words, 2);
	memset(payload(), 0, size), memcpy(payload(), "sample_collect", name), memcpy(payload() + name, request, collect);
	return send_command(get_var, false, size);
}

const char *radio_ask(uint32_t begin_us, int count, int32_t turn, int less)
{
	return send_request(begin_us, (uint32_t)count, narrow, (uint32_t)turn, less, 4 + 2 * (uint32_t)(count / 20));	/* the first value is only half */
}

const char *radio_record(uint32_t begin_us, uint32_t *words, uint32_t *began_us)
{
	enum { whole = 8192, at_once = 340 };		/* words that fit in an answer */
	const uint8_t *d;
	const char *e;
	for (uint32_t at = 0; at < whole; at += at_once) {
		const uint32_t n = whole - at < at_once ? whole - at : at_once;
		if ((e = send_request(at ? 0 : begin_us, at ? 0 : whole, samples, at, 0, 4 * n)) || (e = take_answer(&d, 4 * n))) return e;
		memcpy(words + at, d, 4 * n);
	}
	if ((e = send_request(0, 0, memory, times, 0, 8)) || (e = take_answer(&d, 8))) return e;
	memcpy(began_us, d, 4);
	return NULL;
}

/* The firmware's table of channels: for each 33 numbers of 16 bits (pi5scan/bcm43430.py). On starting the firmware moves it to somewhere in its memory, so it has
 * to be looked for. Only the frequency changes: as text, so to say, and as what the synthesizer divides by. */
enum { row = 66, which = 0, named = 1, also = 17, divider = 20 };

static uint32_t divided(int mhz) { return (uint32_t)((uint64_t)(uint32_t)mhz * 1200 * 65536 / 3740); }	/* a crystal of 37.4 MHz, a third of the frequency, 1/65536 */

static void read_all(uint32_t address, uint8_t *to, uint32_t bytes)	/* whole words */
{
	for (; bytes; address += 4, to += 4, bytes -= 4) { const uint32_t w = word_at(address); memcpy(to, &w, 4); }
}

static bool is_row(const uint16_t *r, int channel, int mhz)
{
	return r[which] == channel && r[named] == mhz && r[also] == mhz && ((uint32_t)r[divider] << 16 | r[divider + 1]) == divided(mhz);
}

static uint32_t find_row(int channel, int mhz)
{
	static uint32_t last;				/* where it was before: likely there again */
	uint8_t all[row + 6];
	uint16_t r[row / 2], before = 0;
	for (uint32_t k = 0; k <= ram_size; k += chunk) {
		const uint32_t a = k ? (k - chunk + ram_size / 2) % ram_size : last & ~(uint32_t)(chunk - 1);	/* it lies in the upper half */
		uint16_t h[chunk / 2];
		inside_read(a, chunk), memcpy(h, buffer + pad, chunk);
		if (!k || a == 0 || a == ram_size / 2) before = 0;
		for (int i = 0; i < chunk / 2; before = h[i++]) {
			const uint32_t at = a + 2 * (uint32_t)i - 2;
			if (before != channel || h[i] != mhz || at + row + 4 > ram_size) continue;
			read_all(at & ~3u, all, row / 4 * 4 + 4), memcpy(r, all + (at & 3), row);
			if (is_row(r, channel, mhz)) return last = at;
		}
	}
	return 0;
}

const char *radio_lend(int channel, int own_mhz, int mhz)
{
	uint8_t all[row / 4 * 4 + 4];
	uint16_t r[row / 2];
	if (mhz && !(row_at = find_row(channel, own_mhz))) return "the firmware's table of channels is nowhere";
	if (!row_at) return NULL;
	const uint32_t from = row_at & ~3u;
	read_all(from, all, sizeof(all)), memcpy(r, all + (row_at & 3), row);
	if (r[which] != channel) return "the firmware's table of channels has moved";
	const int now = mhz ? mhz : own_mhz;
	r[named] = r[also] = (uint16_t)now, r[divider] = (uint16_t)(divided(now) >> 16), r[divider + 1] = (uint16_t)divided(now);
	memcpy(all + (row_at & 3), r, row);
	write_all(from, all, sizeof(all));
	if (!holds(from, all, sizeof(all))) return "the chip's memory does not hold what was sent";
	if (!mhz) row_at = 0;
	return NULL;
}

/* From two lengths, so what beginning and ending take falls out */
const char *radio_rate(float *mega)
{
	enum { times_each = 16 };
	uint32_t took[2] = {0, 0};
	for (int k = 0; k < 2 * times_each; k++) {
		const uint8_t *d;
		uint32_t t[2];
		const char *e = send_request(0, k & 1 ? 8192 : 4096, memory, times, 0, 8);
		if (e || (e = take_answer(&d, 8))) return e;
		memcpy(t, d, 8), took[k & 1] += t[1] - t[0];
	}
	*mega = took[1] > took[0] ? 4096.f * times_each / (float)(took[1] - took[0]) : 0;
	return NULL;
}

const char *radio_take(int8_t *iq, int values, uint32_t *began_us)
{
	const uint8_t *d;
	const char *e = take_answer(&d, 6 + 2 * (uint32_t)values);
	if (e) return e;
	memcpy(began_us, d, 4);
	/* The chip hears the spectrum mirrored: Q the other way round */
	for (int k = 0; k < values; k++) {
		const int8_t q = (int8_t)d[7 + 2 * k];
		iq[2 * k] = (int8_t)d[6 + 2 * k], iq[2 * k + 1] = (int8_t)(q == -128 ? 127 : -q);
	}
	return NULL;
}
