/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Which cell is it? Reads the cell's own message (SIB1): operator, area and identity. For a small processor: 150 KB of memory, which the search for
 * cells (sync.h) does not need meanwhile, and whole numbers wherever it takes long. */
#ifndef PICO_IDENT_H
#define PICO_IDENT_H
#include <stdbool.h>
#include <stdint.h>

enum { ident_values = 8192 };		/* of a record: 0.4 ms */
struct ident {
	int mcc, mnc, mnc_digits, networks;	/* the first of so many networks */
	unsigned tac, cell_id;
	int band, prb, ports;
	bool barred;
};
struct ident_trace {
	int mib_records, control_records, data_records, late;	/* late: records that began at another time than asked for */
	float mib_score, control, offset_hz, late_us;		/* control: how sure the size of the control region is, 1: quite */
	int sfn, dci;
};
enum ident_state { ident_more, ident_done, ident_no_mib, ident_silent, ident_weak };	/* silent: no control message for a SIB1; weak: that, but no message */

int ident_room(void);			/* bytes */
/* room: so much memory. frame_us: when one of the cell's subframes 0 begins, by the chip's clock; slow: as in sync.h; hz: the carrier from the oscillator */
void ident_begin(void *room, int pci, uint32_t frame_us, double slow, double hz);
uint32_t ident_next(uint32_t earliest_us);	/* when the next record should begin */
uint32_t *ident_record(void);			/* where it goes: the chip's words */
enum ident_state ident_add(uint32_t began_us);
const struct ident *ident_result(void);
const struct ident_trace *ident_how(void);
#endif
