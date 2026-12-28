/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Finds LTE cells and their numbers on the Pico W itself: with its Wi-Fi chip as the receiver and its own processor for the computing. Over USB
 * come lines of text; the answers are lines of JSON:
 *   hello                   what this is
 *   on                      starts the Wi-Fi chip as a receiver
 *   scan 640 2650000 ...    searches these carriers, in kHz, with so many records each
 *   round 10000 2650000 ... first the cells heard before, then up to that many ms of what is unknown; carriers to begin with, if any (round.h)
 *   who 2650000 397         which cell is it? Searches the carrier and reads the message of this one, or of all; for a chip that is on
 *   forget                  what was heard before
 *   rates                   the sample rate on every channel
 *   off                     switches the chip off; so does pulling the cable or closing the port
 * And it keeps a log on its own (logger.h), whenever nobody has the port open:
 *   every 300 10000 name 2650000 ...   an observation every so many s, with so many ms for the unknown; 0: none any more. Stays without power.
 *   observe                 one now
 *   time 1798200000         tells the time; the Pico forgets it without power
 *   status, log, clear      the settings; all entries; erases them
 *   battery                 its voltage, and the current into it, if something measures them (battery.h)
 *   wifi ...                a network and a server to hand the log over to (upload.h)
 *   send                    does so now: it restarts for that, and is back after some seconds */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hardware/flash.h"
#include "hardware/sync.h"
#include "hardware/watchdog.h"
#include "pico/stdio_usb.h"
#include "pico/stdlib.h"
#include "tusb.h"

#include "battery.h"
#include "bus.h"
#include "log.h"
#include "logger.h"
#include "radio.h"
#include "round.h"
#include "scan.h"
#include "sleep.h"
#include "sync.h"
#include "upload.h"
#include "wifi.h"

extern const struct scan_data scan_data;	/* data.S */
static bool running, alone;			/* alone: an observation without anybody at the port */

uint32_t clock_us(void) { return time_us_32(); }
void rest_ms(uint32_t ms) { sleep_ms(ms); }
void tell(const char *line) { if (!alone) puts(line); }
bool go_on(void) { return alone ? !stdio_usb_connected() : stdio_usb_connected(); }

/* ---- the log's flash: the last megabyte, which loading a program does not touch ---- */
enum { log_offset = PICO_FLASH_SIZE_BYTES - log_bytes };
const uint8_t *log_flash = (const uint8_t *)(XIP_BASE + log_offset);
void log_erase(uint32_t at)
{
	const uint32_t state = save_and_disable_interrupts();
	flash_range_erase(log_offset + at, log_sector);
	restore_interrupts(state);
}
void log_program(uint32_t at, const uint8_t page[log_page])
{
	const uint32_t state = save_and_disable_interrupts();
	flash_range_program(log_offset + at, page, log_page);
	restore_interrupts(state);
}

const uint8_t *wifi_flash = (const uint8_t *)(XIP_BASE + log_offset - log_sector);	/* the sector before; CMakeLists.txt keeps it free */
void wifi_erase(void) { log_erase((uint32_t)-log_sector); }
void wifi_program(const uint8_t page[256]) { log_program((uint32_t)-log_sector, page); }

/* ---- time, and a watch over all that is done alone ---- */
enum { hung_ms = 8000, look_ms = 500, longest_ms = 1200000, first_after_s = 15, computer_gone_s = 600, rests = 12 };
static const uint32_t same = 0x5a4e0001;		/* the watchdog's own memory survives its restart: this, the start's number, its seconds, and why */
static uint32_t before_s;
static volatile uint32_t end_by_ms;			/* 0: nothing is being done that must come to an end */
static uint32_t seconds(void) { return before_s + (uint32_t)(time_us_64() / 1000000); }

static bool look(repeating_timer_t *t)
{
	(void)t;
	battery_look();
	const uint32_t now = to_ms_since_boot(get_absolute_time());
	if (end_by_ms && (int32_t)(now - end_by_ms) > 0) return true;	/* not fed: it starts anew */
	watchdog_hw->scratch[2] = seconds();
	watchdog_update();
	return true;
}

static void stop(void)
{
	if (running) scan_stop();
	running = false;
}

/* An upload needs the whole memory and the chip with other firmware. So it has a restart to itself, and another one leads back. All that is worth keeping is in the log. */
enum { by_chance = 0, to_send = 1, from_sending = 2 };
static void restart(uint32_t why, uint32_t due_in_s)
{
	stop();
	watchdog_hw->scratch[2] = seconds();
	watchdog_hw->scratch[3] = why << 24 | (due_in_s & 0xffffff);
	watchdog_reboot(0, 0, 10);
	for (;;) tight_loop_contents();
}

static void send_log(uint32_t due_in_s)
{
	enum { send_ms = 120000 };
	struct wifi_settings w;
	struct log_settings s;
	int bytes, sent = 0;
	void *const room = sync_room(&bytes);
	log_settings_get(&s);
	end_by_ms = (to_ms_since_boot(get_absolute_time()) + send_ms) | 1;
	const char *e = wifi_settings_get(&w) ? wifi_upload(&w, s.name[0] ? s.name : "pico", seconds, room, bytes, &sent) : "wifi: no network is set";
	logger_trouble(e, seconds());
	const uint32_t took = seconds() - before_s;
	restart(from_sending, due_in_s > took ? due_in_s - took : 0);
}

static void done(const char *what, const char *wrong, uint32_t since)
{
	if (wrong) printf("{\"error\":\"%s: %s\"}\n", what, wrong), stop();
	else printf("{\"done\":\"%s\",\"ms\":%lu}\n", what, (unsigned long)(clock_us() - since) / 1000);
}

static const char *observe(void)
{
	struct log_settings s;
	log_settings_get(&s);
	stop();
	end_by_ms = (to_ms_since_boot(get_absolute_time()) + longest_ms) | 1;
	const char *e = logger_observe(&scan_data, &s, seconds);
	end_by_ms = 0;
	return e;
}

static void obey(char *line)
{
	const uint32_t since = clock_us();
	char *next, *what = strtok_r(line, " ", &next);
	if (!what) return;
	if (!strcmp(what, "hello")) puts("{\"name\":\"pi5-lte-scan scan 3\"}");
	else if (!strcmp(what, "on")) {
		const char *e = running ? NULL : scan_start(&scan_data);
		running = true;
		done(what, e, since);
	} else if (!strcmp(what, "off")) stop(), done(what, NULL, since);
	else if (!strcmp(what, "rates")) done(what, running ? scan_rates() : "not switched on", since);
	else if (!strcmp(what, "scan")) {
		const char *word = strtok_r(NULL, " ", &next), *e = running ? NULL : "not switched on";
		const int records = word ? atoi(word) : 0;
		if (!e && (records < 100 || records > 5000)) e = "100 to 5000 records";
		while (!e && (word = strtok_r(NULL, " ", &next)) && stdio_usb_connected()) e = scan_carrier(atoi(word), records);
		done(what, e, since);
	} else if (!strcmp(what, "round")) {
		int khz[16], n = 0;
		const char *word = strtok_r(NULL, " ", &next);
		const int discover_ms = word ? atoi(word) : 0;
		while (n < 16 && (word = strtok_r(NULL, " ", &next))) khz[n++] = atoi(word);
		done(what, running ? round_go(discover_ms, khz, n, NULL) : "not switched on", since);
	} else if (!strcmp(what, "who")) {
		const char *khz = strtok_r(NULL, " ", &next), *pci = strtok_r(NULL, " ", &next);
		done(what, !running ? "not switched on" : khz ? scan_who(atoi(khz), pci ? atoi(pci) : -1) : "which carrier?", since);
	} else if (!strcmp(what, "forget")) round_forget(), done(what, NULL, since);
	else if (!strcmp(what, "observe")) done(what, observe(), since);
	else if (!strcmp(what, "send")) done(what, NULL, since), stdio_flush(), sleep_ms(200), restart(to_send, first_after_s);
	else {
		const char *wrong = NULL;
		if (logger_obeys(what, next, seconds(), &wrong)) done(what, wrong, since);
		else puts("{\"error\":\"unknown command\"}");
	}
}

int main(void)
{
	static char line[256];
	static repeating_timer_t looks;
	unsigned n = 0;
	const bool again = watchdog_caused_reboot() && watchdog_hw->scratch[0] == same, hung = again && watchdog_enable_caused_reboot();
	const uint32_t why = again && !hung ? watchdog_hw->scratch[3] >> 24 : by_chance, due_in_s = watchdog_hw->scratch[3] & 0xffffff;
	const bool goes_on = hung || why;
	log_open();
	const uint16_t boot = goes_on ? (uint16_t)watchdog_hw->scratch[1] : (uint16_t)(log_boot() + 1);
	before_s = goes_on ? watchdog_hw->scratch[2] + (hung ? hung_ms / 1000 : 0) : 0;	/* the same start goes on */
	watchdog_hw->scratch[3] = 0;
	if (why == to_send) {
		logger_begin(seconds(), boot, by_returning);
		add_repeating_timer_ms(look_ms, look, NULL, &looks);
		watchdog_enable(hung_ms, true);
		send_log(due_in_s);
	}
	stdio_usb_init();
	bus_setup();
	battery_open();
	watchdog_hw->scratch[0] = same, watchdog_hw->scratch[1] = boot, watchdog_hw->scratch[2] = before_s;
	logger_begin(seconds(), boot, hung ? by_hanging : why ? by_returning : by_power);
	add_repeating_timer_ms(look_ms, look, NULL, &looks);
	watchdog_enable(hung_ms, true);

	uint32_t due = seconds() + (why ? due_in_s : first_after_s), usb_until = seconds(), sent_s = seconds();
	bool sent = goes_on;		/* also if an upload has hung: not again at once */
	bool computer = false;
	for (;;) {
		if (tud_ready()) usb_until = seconds(), computer = true;
		if (stdio_usb_connected()) {
			const int c = getchar_timeout_us(100000);
			if (c < 0) continue;
			if (c != '\n' && c != '\r') {
				if (n < sizeof(line) - 1) line[n++] = (char)c;
				continue;
			}
			line[n] = 0, n = 0;
			obey(line);
			continue;
		}
		stop(), n = 0;
		sleep_ms(50);		/* this one rests, waiting for a letter does not */
		struct log_settings s;
		log_settings_get(&s);
		if (!s.every_s) continue;
		if ((int32_t)(seconds() - due) >= 0) {
			alone = true;
			const char *e = observe();
			alone = false;
			if (e && !strcmp(e, "stopped")) due = seconds() + first_after_s;	/* somebody opened the port: once more when they have gone */
			else {
				while ((int32_t)(seconds() - due) >= 0) due += s.every_s;
				struct wifi_settings w;
				if (wifi_settings_get(&w) && w.every_min && (!sent || seconds() - sent_s + s.every_s / 2 >= 60u * w.every_min) && upload_waiting()) restart(to_send, due - seconds());
			}
		} else if ((int32_t)(due - seconds()) > (int32_t)s.every_s) due = seconds() + s.every_s;	/* it has been changed */
		/* A computer may let its ports sleep while nobody has them open, and could not wake this one from its sleep */
		else if ((int32_t)(seconds() - usb_until) > (computer ? computer_gone_s : first_after_s)) {
			watchdog_disable();
			tud_disconnect();	/* a computer plugged in meanwhile would get no answer and give up; so it sees a new device afterwards */
			/* Now and then the battery's board measures meanwhile */
			static unsigned slept;
			const uint32_t since = seconds();
			const bool measure = slept++ % rests == 0 && due - since > 2;
			int mv, tenth_ma;
			if (measure) battery_rest();
			sleep_deep(time_us_64() + 1000000ull * (due - since));
			if (measure && battery_rested(&mv, &tenth_ma)) logger_rested(seconds(), seconds() - since, mv, tenth_ma);
			tud_connect();
			watchdog_enable(hung_ms, true);
		}
	}
}
