/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Where a cell puts its messages: the layout of the control region, and what a control message says about the place of the data. 36.211 6.2.4,
 * 6.2.3.2, 36.212 5.3.3.1, 36.213 7.1. No signal in here, only whole numbers: for the computer (sib.c) and the Pico (pico/ident.c). The control region's layout
 * (lte_regs) follows NoModem's cell_regs.c. */
#include "grant.h"

#include <string.h>

/* ---- the control region ---- */

/* Resource element groups (REGs), as nsc x symbol + first tone. mi: PHICH groups per subframe, 1 with FDD, 0 to 2 with TDD
 * (depends on the uplink pattern that only SIB1 tells). 36.211 6.2.4, 6.7.4, 6.8.5, 6.9.3. */
void lte_regs(const struct sib_cell *c, int mi, struct lte_regs *out)
{
	static const uint8_t perm[32] = {1, 17, 9, 25, 5, 21, 13, 29, 3, 19, 11, 27, 7, 23, 15, 31,
					 0, 16, 8, 24, 4, 20, 12, 28, 2, 18, 10, 26, 6, 22, 14, 30};
	static const int ng[4][2] = {{1, 6}, {1, 2}, {1, 1}, {2, 1}};
	const int nsc = 12 * c->nprb;
	const bool four = c->ports == 4;
	static uint16_t reg[max_regs], list[3][3 * 100], tmp[max_regs];	/* static: a Pico has 4 KB for the stack */
	static bool used[max_regs];
	memset(used, 0, sizeof(used));
	int n = 0, count[3] = {0};
	/* In order of the tone, then the symbol. Six tones wide where CRS may be, else four. */
	for (int k = 0; k < nsc; k++)
		for (int l = 0; l < 3; l++)
			if (k % (l == 0 || (l == 1 && four) ? 6 : 4) == 0) reg[n++] = (uint16_t)(nsc * l + k);
	for (int i = 0; i < 4; i++) {
		const int k = (6 * (c->pci % (2 * c->nprb)) + i * c->nprb / 2 * 6) % nsc;
		for (int r = 0; r < n; r++)
			if (reg[r] == k) used[r] = true, out->pcfich[i] = reg[r];
	}
	for (int r = 0; r < n; r++)
		if (!used[r]) list[reg[r] / nsc][count[reg[r] / nsc]++] = (uint16_t)r;
	const int groups = mi * ((ng[c->phich_res][0] * c->nprb + 8 * ng[c->phich_res][1] - 1) / (8 * ng[c->phich_res][1]));
	for (int m = 0; m < groups; m++)
		for (int i = 0; i < 3; i++) {
			const int l = c->phich_ext ? i : 0, nl = count[l];
			used[list[l][(c->pci * nl / count[0] + m + i * nl / 3) % nl]] = true;
		}
	for (int cfi = 1; cfi <= 3; cfi++) {
		int m = 0;
		for (int r = 0; r < n; r++)
			if (!used[r] && reg[r] / nsc < cfi) tmp[m++] = reg[r];
		const int rows = (m + 31) / 32, fill = 32 * rows - m;
		for (int j = 0, k = 0; j < 32; j++)
			for (int i = 0; i < rows; i++) {
				const int at = 32 * i + perm[j] - fill;
				if (at >= 0) out->pdcch[cfi - 1][at] = tmp[((k++ - c->pci) % m + m) % m];
			}
		out->cce[cfi - 1] = m / 9;
	}
}

/* ---- where the message is ---- */

static int log2_up(int v)
{
	int n = 0;
	while (1 << n < v) n++;
	return n;
}

static bool riv_split(int riv, int n, int *start, int *len)
{
	int l = riv / n + 1, s = riv % n;
	if (l + s > n) l = n - l + 2, s = n - 1 - s;
	*start = s, *len = l;
	return l >= 1 && s >= 0 && l + s <= n;
}

static int gap_of(int nprb, bool second)
{
	if (nprb <= 10) return (nprb + 1) / 2;
	if (nprb == 11) return 4;
	if (nprb <= 19) return 8;
	if (nprb <= 26) return 12;
	if (nprb <= 44) return 18;
	if (nprb <= 49) return 27;
	if (nprb <= 63) return second ? 9 : 27;
	if (nprb <= 79) return second ? 16 : 32;
	return second ? 16 : 48;
}

static int vrbs(int nprb, bool second)
{
	const int gap = gap_of(nprb, second);
	if (second) return nprb / (2 * gap) * 2 * gap;
	return 2 * (gap < nprb - gap ? gap : nprb - gap);
}

/* Virtual to physical resource blocks (36.211 6.2.3.2): spread over the width, the second slot half a turn on. */
static void distribute(int nprb, bool second, int start, int len, bool prb[2][100])
{
	const int gap = gap_of(nprb, second), unit = second ? 2 * gap : vrbs(nprb, false);
	const int p = nprb <= 10 ? 1 : nprb <= 26 ? 2 : nprb <= 63 ? 3 : 4;
	const int rows = (unit + 4 * p - 1) / (4 * p) * p, null = 4 * rows - unit;
	for (int v = start; v < start + len; v++) {
		const int n = v % unit, base = unit * (v / unit);
		const int one = 2 * rows * (n % 2) + n / 2, two = rows * (n % 4) + n / 4;
		int even;
		if (null && n >= unit - null) even = n % 2 ? one - rows : one - rows + null / 2;
		else even = null && n % 4 >= 2 ? two - null / 2 : two;
		for (int s = 0; s < 2; s++) {
			const int q = s ? (even + unit / 2) % unit : even;
			const int phys = base + (q < unit / 2 ? q : q + gap - unit / 2);
			if (phys >= 0 && phys < nprb) prb[s][phys] = true;
		}
	}
}

int lte_size_1a(const struct sib_cell *c)
{
	const int n = log2_up(c->nprb * (c->nprb + 1) / 2) + (c->tdd ? 18 : 15);
	static const uint8_t odd[] = {12, 14, 16, 20, 24, 26, 32, 40, 44, 56};
	for (unsigned i = 0; i < sizeof(odd); i++)
		if (n == odd[i]) return n + 1;
	return n;
}

int lte_size_1c(const struct sib_cell *c)
{
	const int n = vrbs(c->nprb, false) / (c->nprb < 50 ? 2 : 4);
	return (c->nprb >= 50) + log2_up(n * (n + 1) / 2) + 5;
}

static int take(const uint8_t **b, int n)
{
	int v = 0;
	while (n-- > 0) v = v << 1 | *(*b)++;
	return v;
}

bool lte_read_1a(const struct sib_cell *c, const uint8_t *b, struct lte_grant *g)
{
	static const uint16_t tbs2[27] = {32, 56, 72, 104, 120, 144, 176, 224, 256, 296, 328, 376, 440, 488, 552, 600, 632, 696, 776,
					  840, 904, 1000, 1064, 1128, 1192, 1256, 1480};
	static const uint16_t tbs3[27] = {56, 88, 144, 176, 208, 224, 256, 328, 392, 456, 504, 584, 680, 744, 840, 904, 968, 1064, 1160,
					  1288, 1384, 1480, 1608, 1736, 1800, 1864, 2216};
	int start, len;
	memset(g, 0, sizeof(*g));
	if (take(&b, 1) != 1) return false;	/* 0: format 0 */
	const bool spread = take(&b, 1);
	const int riv = take(&b, log2_up(c->nprb * (c->nprb + 1) / 2)), mcs = take(&b, 5);
	take(&b, c->tdd ? 4 : 3);
	const bool second = take(&b, 1) && c->nprb >= 50;	/* the "new data" bit: the wider or the narrower gap */
	g->rv = take(&b, 2);
	const int tpc = take(&b, 2);
	if (mcs > 26 || !riv_split(riv, c->nprb, &start, &len)) return false;
	g->tbs = tpc & 1 ? tbs3[mcs] : tbs2[mcs];
	g->nprb = len;
	if (spread) {
		if (start + len > vrbs(c->nprb, second)) return false;
		distribute(c->nprb, second, start, len, g->prb);
	} else {
		for (int i = start; i < start + len; i++) g->prb[0][i] = g->prb[1][i] = true;
	}
	return true;
}

bool lte_read_1c(const struct sib_cell *c, const uint8_t *b, struct lte_grant *g)
{
	static const uint16_t tbs[32] = {40, 56, 72, 120, 136, 144, 176, 208, 224, 256, 280, 296, 328, 336, 392, 488,
					 552, 600, 632, 696, 776, 840, 904, 1000, 1064, 1128, 1224, 1288, 1384, 1480, 1608, 1736};
	int start, len;
	memset(g, 0, sizeof(*g));
	const bool second = c->nprb >= 50 && take(&b, 1);
	const int unit = c->nprb < 50 ? 2 : 4, n1 = vrbs(c->nprb, false) / unit, n = vrbs(c->nprb, second) / unit;
	if (!riv_split(take(&b, log2_up(n1 * (n1 + 1) / 2)), n, &start, &len)) return false;
	g->tbs = tbs[take(&b, 5)];
	g->rv = -1;
	g->nprb = len * unit;
	distribute(c->nprb, second, start * unit, len * unit, g->prb);
	return true;
}
