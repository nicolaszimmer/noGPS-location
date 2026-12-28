/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* A log in the Pico's flash, for a Pico on its own. Entries are only ever added; when all is full, the oldest 4 KB go. Power may fail at any time:
 * what was written before stays readable. */
#ifndef PICO_LOG_H
#define PICO_LOG_H
#include <stdbool.h>
#include <stdint.h>

enum { log_page = 256, log_sector = 4096, log_sectors = 256, log_bytes = log_sectors * log_sector, log_longest = 240 };
enum { settings_sectors = 2 };	/* at the begin: the settings, by turns in one or the other */

/* What the program or the test provides: log_bytes of flash */
extern const uint8_t *log_flash;
extern void log_erase(uint32_t at);				/* a sector: all bits become 1 */
extern void log_program(uint32_t at, const uint8_t page[log_page]);	/* 1 may become 0; where the page has 0xff nothing changes */

enum log_kind { log_begin = 1, log_seen = 2, log_clock = 3, log_trouble = 4, log_named = 5, log_rested = 6, log_handed = 7 };
/* The bodies, all little endian. seconds: since the Pico has had power without a break, which boot counts. */
struct log_when { uint32_t seconds; uint16_t boot; };
struct log_cell {		/* 8 bytes */
	uint16_t carrier;	/* in 100 kHz */
	uint16_t pci;		/* and what is known about it: */
	int8_t snr;		/* in half dB */
	uint8_t level;		/* dB */
	uint16_t after;		/* its PSS after the first cell's, in 0.1 us; they come every 5 ms */
};
enum { cell_missing = 1 << 15, cell_unconfirmed = 1 << 14, cell_clear = 1 << 13, cell_apart = 1 << 12, cell_named = 1 << 11 };
/* apart: after is not known; named: the last log_named entry before for this carrier and number says which cell it is */
enum { most_logged = 28 };
enum { log_moved = 1, log_brief = 2 };	/* all known cells are missing; only a short look at those with a name, the most likely of which was there */
struct log_observation {
	uint32_t seconds;	/* when it began */
	uint16_t boot;
	uint16_t took;		/* in 0.1 s */
	uint16_t discovered;	/* the band up to here, in 0.1 % */
	uint8_t moved, cells;	/* moved: log_moved, log_brief */
	uint16_t mv;		/* the battery's mean voltage meanwhile; 0: nothing measures it */
	int16_t tenth_ma;	/* and its current; above 0: into it */
	struct log_cell cell[most_logged];
};
struct log_name {		/* a cell's own message */
	uint32_t seconds;	/* when it was read */
	uint16_t boot, carrier, pci, mcc, mnc;
	uint8_t mnc_digits, band;
	uint32_t cell_id;
	uint16_t tac;
	uint8_t prb, ports;
};
struct log_rest {		/* what the battery gave while the Pico slept, at the end of that */
	uint32_t seconds;	/* when it woke up */
	uint16_t boot, mv;
	int16_t tenth_ma;	/* above 0: into it */
	uint16_t slept;		/* in seconds */
};
struct log_sent {		/* the server has all observations up to this one */
	uint32_t seconds;	/* now */
	uint16_t boot, upto_boot;
	uint32_t upto_seconds;
};
_Static_assert(sizeof(struct log_name) == 24, "no gaps");
_Static_assert(sizeof(struct log_observation) <= log_longest, "an observation has to fit into an entry");

void log_open(void);				/* after a start, before anything else */
bool log_add(enum log_kind kind, const void *body, int bytes);
void log_clear(void);				/* takes up to a minute if the log is full */
uint16_t log_boot(void);			/* the number of the newest start in it */

/* All entries, oldest first: begin with {0}. false: that was the last. */
struct log_place { int count, at; };
bool log_next(struct log_place *p, enum log_kind *kind, const uint8_t **body, int *bytes);
int log_used(void);				/* bytes, whole sectors */

struct log_settings {
	uint32_t every_s;			/* from one observation's begin to the next one's; 0: no log */
	uint32_t discover_ms;
	uint16_t carriers;
	uint16_t carrier[12];			/* in 100 kHz: where to begin if nothing is known */
	char name[16];
	uint16_t full_min;			/* while the most likely cell with a name stays, all others are observed only every so many minutes; 0: always. In settings from
						 * before it was there, 0 is what stood here */
};
_Static_assert(sizeof(struct log_settings) == 52, "settings of older versions have to stay readable");
void log_settings_get(struct log_settings *s);	/* all 0 if there are none */
void log_settings_put(const struct log_settings *s);
#endif
