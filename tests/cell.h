/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* A test cell: what an LTE cell sends that nobody uses. Sync signals, pilots, MIB and SIB1, on resource elements. To test the receivers with, as numbers;
 * nothing here can transmit. The message says: test network 001-01, barred, reserved for the operator. */
#ifndef TEST_CELL_H
#define TEST_CELL_H
#include <complex.h>
#include <stdbool.h>
#include <stdint.h>

enum { cell_tones = 1200, cell_symbols = 14, cell_message_most = 277 };
struct cell {
	int pci, prb, ports;			/* 6, 15, 25, 50, 75, 100 resource blocks; 1, 2 or 4 antennas */
	int phich;				/* room for answers to phones, 0 to 3: 1/6, 1/2, 1 or 2 times the usual */
	int cfi;				/* symbols of the control region, 1 to 3; with 6 blocks it has one more, and 3 is not supported */
	int cce, level;				/* SIB1's control message: where, and on how many elements, 4 or 8 */
	int first, blocks, mcs, column;		/* and its data: resource blocks, and the size by mcs and column (2 or 3) */
	uint8_t message[cell_message_most];
	int bytes;				/* as many as the size says */
};

/* A message for the cell. Returns its bits. */
int cell_sib1(uint8_t message[cell_message_most], unsigned area, unsigned identity, int band);
/* Fills in cfi to column for the message of so many bits: the smallest size, in as many blocks as make it robust. false: no place for it */
bool cell_plan(struct cell *c, int bits);
/* What port p sends in a subframe (0 to 9) of a frame (0 to 1023): nothing: 0 */
void cell_grid(const struct cell *c, int frame, int subframe, int p, float complex y[cell_symbols][cell_tones]);
#endif
