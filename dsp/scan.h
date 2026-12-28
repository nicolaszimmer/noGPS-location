/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* What a cell tells every phone: SIB1 (sib1.c) and the lists of neighbours in SIB4 and SIB5 (si.c). */
#ifndef SCAN_H_
#define SCAN_H_

#include <stdbool.h>
#include <stdint.h>

struct sib1_info {
	int nplmn, band;
	struct {
		int mcc, mnc, mnc_digits;
	} plmn[6];
	unsigned tac, cell_id;
	bool barred, tdd;
	int uplink;		/* TDD: which subframes are the phones', 0..6 (36.211 table 4.2-2) */
	/* When the other system information comes, in messages of one or more blocks each */
	int window, nsi;	/* ms every message has to itself; how many messages. 0: not told */
	struct {
		int period;	/* frames of 10 ms */
		uint64_t sibs;	/* bit n: SIB n is in it */
	} si[32];
};
int sib1_cell(const uint8_t *b, int size, struct sib1_info *out);

enum { most_carriers = 16, most_named = 16 };
struct named_cells {
	int n;
	short pci[most_named];
};
struct si_info {
	uint64_t sibs;		/* bit n: SIB n was in the message (and read, for 2 to 5) */
	bool rest;		/* more followed, of a kind that is not read */
	struct named_cells own;	/* SIB4: cells on the same carrier */
	int ncarriers;		/* SIB5: the operator's other LTE carriers */
	struct {
		int earfcn, prb;
		int priority;	/* 0..7, 7: preferred by phones; -1: not told */
		struct named_cells cells;
	} carrier[most_carriers];
};
int si_read(const uint8_t *b, int size, struct si_info *out);
#endif
