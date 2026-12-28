/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef GRANT_H_
#define GRANT_H_
#include <stdbool.h>
#include <stdint.h>

#include "lte.h"

enum { max_regs = 800 };

/* Resource element groups (REGs) of four data tones each, as tones x symbol + first tone */
struct lte_regs {
	uint16_t pcfich[4], pdcch[3][max_regs];
	int cce[3];
};
void lte_regs(const struct sib_cell *c, int mi, struct lte_regs *out);

/* What a control message grants */
struct lte_grant {
	bool prb[2][100];	/* per slot */
	int nprb, tbs, rv;	/* rv -1: not told (format 1C) */
};
/* The control messages' sizes, and what they say; false: nonsense */
int lte_size_1a(const struct sib_cell *c);
int lte_size_1c(const struct sib_cell *c);
bool lte_read_1a(const struct sib_cell *c, const uint8_t *bits, struct lte_grant *g);
bool lte_read_1c(const struct sib_cell *c, const uint8_t *bits, struct lte_grant *g);
#endif
