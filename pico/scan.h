/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* A scan: which cells send on given carriers? Reports in lines of JSON. */
#ifndef PICO_SCAN_H
#define PICO_SCAN_H
#include <stdbool.h>
#include <stdint.h>

#include "ident.h"

/* The file of 'pi5-lte-scan pico --data': this, then the three parts one after the other, each filled up to whole words */
struct scan_data {
	char magic[8];			/* P5PICO1 */
	uint32_t bytes[3];		/* firmware, settings, channels */
	uint16_t lo_mhz[12];		/* the oscillator on each Wi-Fi channel, 0: none for LTE */
};

const char *scan_start(const struct scan_data *data);	/* NULL, or what is wrong */
const char *scan_carrier(int khz, int records);		/* records of 0.4 ms for the search; 640 are plenty */
struct scan_cell {
	int khz, pci;
	uint32_t at_us, jumped;			/* one of its PSS, by the chip's clock; scan_jumped then */
	float part_us;				/* and what at_us has been rounded by: 1 us is 300 m */
	float snr_db, level_db, sss;
	bool second;				/* that one is of subframe 5, not 0 */
};
enum { scan_most = 12 };
extern struct scan_cell scan_found[scan_most];		/* what the last search has found */
extern int scan_many;

/* For round.c. All report the cells they find. unsure: how far the crystal may be off by now. */
const char *scan_whole(int khz, int records, double unsure, int checks);	/* at any time in the 5 ms; so many places at most */
const char *scan_near(int khz, uint32_t at_us, int records);			/* only within 0.1 ms of when something is expected, by the chip's clock;
									 * nothing if the chip had to be started anew, see scan_starts */
const char *scan_glance(int khz, int records, float *score, uint32_t *at_us);	/* the clearest PSS: a hint, no cell */
/* Which cell is it? Reads the message of a cell that has just been found. state: how that went; if it is ident_done, see ident_result */
const char *scan_identity(const struct scan_cell *cell, enum ident_state *state);
const char *scan_who(int khz, int pci);			/* searches a carrier and reads this cell's message, or all of its cells' (-1) */
extern bool scan_quiet;				/* do not tell which cells are found */
double scan_crystal(void);
void scan_expect(double crystal);
extern int scan_starts;				/* the chip's clock begins anew each time */
uint32_t scan_jumped(void);			/* by how much its clock has jumped in all: times from before have to be moved by the difference */
extern int scan_jumps;				/* how often */

const char *scan_rates(void);				/* the sample rate on every channel */
void scan_stop(void);

extern bool go_on(void);		/* false: stop as soon as possible */
extern void tell(const char *line);	/* what the program or the test provides, as clock_us and rest_ms in radio.h */
#endif
