/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Scans that remember: first the cells heard before, then a part of what is unknown. The memory only tells where and when to listen. What counts as a
 * cell is the same as in any other scan. */
#ifndef PICO_ROUND_H
#define PICO_ROUND_H
#include <stdbool.h>

#include "ident.h"

/* wanted: carriers to search now if nothing is known there. brief: only the marked cells, if the most likely of them is there; else all of it. It says then which it was;
 * or NULL */
const char *round_go(int discover_ms, const int *wanted_khz, int wanted, bool *brief);
void round_forget(void);

/* What the last round has found out: the cells heard, the strongest first, then those that it listened for in vain */
struct round_cell {
	int khz, pci;
	float snr_db, level_db;
	float after_us;			/* its PSS after the first one's, 0 to 5000; negative: not known */
	bool missing, unconfirmed, clear;
};
int round_result(const struct round_cell **cells);
bool round_moved(void);
/* Which cell is it? Finds a cell of the last round again, so that its time is known exactly, and reads its message; see scan_identity. The chip still has to be on. */
const char *round_read(int khz, int pci, enum ident_state *state);
int round_band(void);			/* how far the discovery has come, in 0.1 % */
bool round_remembers(void);
void round_mark(int khz, int pci);		/* a cell worth a short look */
void round_unmark(void);			/* none is */		/* any cell at all */
#endif
