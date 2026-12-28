/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* The Pico's scan for a computer: in place of the bus and the clock, functions of the test (tests/test_pico_scan.py). And what the code in the
 * chip makes of a recording, the same as in firmware-src/bcm43430.c. */
#include <math.h>

#include "../pico/bus.h"
#include "../pico/radio.h"
#include "../pico/scan.h"
#include "../pico/log.h"
#include "../pico/battery.h"
#include "../pico/upload.h"
#include <string.h>

uint32_t buffer[1 + pad + most / 4 + 1];

struct host {
	int (*power)(int on);
	uint32_t (*get)(uint32_t function, uint32_t address, uint32_t bytes);
	void (*put)(uint32_t function, uint32_t address, uint32_t bytes, uint32_t value);
	void (*read)(uint32_t address, uint32_t bytes, void *to);
	void (*write)(uint32_t address, uint32_t bytes, const void *from);
	int (*send)(uint32_t bytes, const void *from);
	int (*receive)(uint32_t us, void *to);	/* bytes, 0: timeout, negative: broken */
	uint32_t (*clock)(void);
	void (*rest)(uint32_t ms);
	void (*tell)(const char *line);
} host;

void host_is(const struct host *h) { host = *h; }
int chip_on(bool on) { return host.power(on); }
uint32_t get(unsigned function, uint32_t address, unsigned bytes) { return host.get(function, address, bytes); }
void put(unsigned function, uint32_t address, unsigned bytes, uint32_t value) { host.put(function, address, bytes, value); }
void inside_read(uint32_t address, unsigned bytes) { host.read(address, bytes, buffer + pad); }
void inside_write(uint32_t address, unsigned bytes) { host.write(address, bytes, buffer + 1); }
int packet_send(unsigned bytes) { return host.send(bytes, buffer + 1); }
int packet_get(uint32_t us, unsigned *bytes)
{
	const int n = host.receive(us, buffer);
	*bytes = n > 0 ? (unsigned)n : 0;
	return n > 0 ? ok : n ? bad_packet : timed_out;
}
bool wait_for(unsigned function, uint32_t address, unsigned bytes, uint32_t bit, uint32_t us)
{
	for (const uint32_t since = host.clock(); host.clock() - since < us;) if (get(function, address, bytes) & bit) return true;
	return false;
}
uint32_t clock_us(void) { return host.clock(); }
void rest_ms(uint32_t ms) { host.rest(ms); }
void tell(const char *line) { host.tell(line); }
bool go_on(void) { return true; }

/* The battery's board: measures only between begin and end */
int battery_mv, battery_tenth_ma;		/* 0 mV: there is none */
static bool measuring;
void battery_begin(void) { measuring = true; }
bool battery_end(int *mv, int *tenth_ma)
{
	const bool did = measuring && battery_mv;
	if (did) *mv = battery_mv, *tenth_ma = battery_tenth_ma;
	measuring = false;
	return did;
}

/* Two cells in one recording; the second's zero point, 30 and 20, once is enough */
void host_add(uint32_t *a, const uint32_t *b, int n)
{
	for (; n--; a++, b++) *a = (*a & 0x84000000) | (((*a >> 13) + (*b >> 13) - 30) & 0x1fff) << 13 | ((*a + *b - 20) & 0x1fff);
}

/* One of the chip's own tones: hz from its oscillator, at_us: when the recording began by its clock */
void host_tone(uint32_t *a, int n, double hz, double at_us, double size)
{
	for (int k = 0; k < n; k++) {
		const double angle = 2 * M_PI * fmod(hz * (at_us * 1e-6 + k / 20.4e6), 1);
		a[k] = (a[k] & 0x84000000) | (((a[k] >> 13) + (uint32_t)lround(size * cos(angle))) & 0x1fff) << 13 | ((a[k] - (uint32_t)lround(size * sin(angle))) & 0x1fff);
	}
}

void host_narrow(const uint32_t *words, int values, uint32_t step, int less, int8_t *to)
{
	int32_t rise[2] = {0, 0};
	uint32_t turn = 1u << 26;
	for (int n = 0; n < values; n++, to += 2) {
		int32_t i1 = 0, i2 = 0, q1 = 0, q2 = 0;
		for (int k = 0; k < 20; k++, turn += step) {
			const int32_t v = (int32_t)*words++, i = v << 6 >> 19, q = v << 19 >> 19;
			const int32_t c = lround(127 * cos((turn >> 27) * 0.19634954084936207)), s = lround(127 * sin((turn >> 27) * 0.19634954084936207));
			i2 += i1 += i * c + q * s, q2 += q1 += q * c - i * s;
		}
		const int32_t a = (rise[0] + i2) >> less, b = (rise[1] + q2) >> less;
		rise[0] = 21 * i1 - i2, rise[1] = 21 * q1 - q2;
		to[0] = (int8_t)(a > 127 ? 127 : a < -128 ? -128 : a), to[1] = (int8_t)(b > 127 ? 127 : b < -128 ? -128 : b);
	}
}

/* Flash: writing only makes ones to zeros, a sector at a time becomes all ones. The power can fail after any byte; then nothing more happens. */
static uint8_t cells[log_bytes];
const uint8_t *log_flash = cells;
uint32_t flash_wrong, flash_erased[log_sectors];	/* attempts to make a one; how often each sector was erased */
int64_t flash_left = -1;				/* bytes until the power fails, -1: never */

void flash_new(int byte) { memset(cells, byte, sizeof(cells)), memset(flash_erased, 0, sizeof(flash_erased)), flash_wrong = 0, flash_left = -1; }
uint8_t *flash_bytes(void) { return cells; }

void log_erase(uint32_t at)
{
	flash_wrong += at % log_sector || at >= log_bytes;
	flash_erased[at / log_sector]++;
	/* Cut off in the middle a sector holds anything: here half of it is still old */
	for (uint32_t k = 0; k < log_sector && flash_left; k++) cells[at + k] = 0xff, flash_left -= flash_left > 0;
}

void log_program(uint32_t at, const uint8_t page[log_page])
{
	flash_wrong += at % log_page || at >= log_bytes;
	for (uint32_t k = 0; k < log_page; k++) {
		if (page[k] == 0xff) continue;
		if (!flash_left) return;
		flash_wrong += (page[k] & ~cells[at + k]) != 0;
		cells[at + k] &= page[k], flash_left -= flash_left > 0;
	}
}

/* The sector for the network's settings, and the way to a server: the test's */
static uint8_t before[log_sector];
const uint8_t *wifi_flash = before;
uint8_t *flash_before(void) { return before; }
void wifi_erase(void) { memset(before, 0xff, sizeof(before)); }
void wifi_program(const uint8_t page[256]) { for (int k = 0; k < 256; k++) flash_wrong += (page[k] & ~before[k]) != 0, before[k] &= page[k]; }
static struct { const char *(*open)(const char *host); int (*send)(const void *data, int bytes); int (*receive)(void *data, int most); void (*close)(void); } way;
void host_way(const void *functions) { memcpy(&way, functions, sizeof(way)); }
static bool way_send(const void *data, int bytes) { return way.send(data, bytes); }
const char *host_upload(const char *name, uint32_t (*seconds)(void), int *sent)
{
	static char room[28 * 1024];
	struct wifi_settings w;
	const struct upload_link link = {way.open, way_send, way.receive, way.close};
	return wifi_settings_get(&w) ? upload_log(&w, name, &link, seconds, room, sizeof(room), sent) : "wifi: no network is set";
}
