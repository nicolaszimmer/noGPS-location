/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* 36.211, 36.212, 36.213 and 36.331, each step at its place. Compared value by value with what srsRAN's base station sends (tests/test_cell.py). */
#include "cell.h"

#include <math.h>
#include <string.h>

#include "cell_search.h"
#include "grant.h"
#include "lte.h"

void cs_sss_values(int nid1, int nid2, int sf, int8_t d[62]);

enum { to_all = 0xffff };		/* SI-RNTI: the message is for everybody */

/* ---- the message (36.331, packed by X.691) ---- */

static int put(uint8_t *b, int at, unsigned value, int bits)
{
	for (; bits; at++) if (value >> --bits & 1) b[at / 8] |= (uint8_t)(0x80 >> at % 8);
	return at;
}

int cell_sib1(uint8_t m[cell_message_most], unsigned area, unsigned identity, int band)
{
	int n = 0;
	memset(m, 0, cell_message_most);
	n = put(m, n, 1, 2);			/* one of the known kinds: SIB1 */
	n = put(m, n, 0, 3);			/* no p-Max, not TDD, no extension */
	n = put(m, n, 0, 1);			/* no closed group's number */
	n = put(m, n, 0, 3);			/* one network: */
	n = put(m, n, 1, 1), n = put(m, n, 0x001, 12);	/* 001, */
	n = put(m, n, 0, 1), n = put(m, n, 0x01, 8);	/* 01: the test network, */
	n = put(m, n, 0, 1);			/* reserved for the operator */
	n = put(m, n, area, 16), n = put(m, n, identity, 28);
	n = put(m, n, 0, 1);			/* barred, */
	n = put(m, n, 1, 1);			/* and so are others on this carrier */
	n = put(m, n, 0, 1);			/* no closed group */
	n = put(m, n, 0, 1), n = put(m, n, 0, 6);	/* at least -140 dBm */
	n = put(m, n, (unsigned)band - 1, 6);
	n = put(m, n, 0, 5), n = put(m, n, 6, 3), n = put(m, n, 0, 5);	/* one more message, every 512 frames: it has to name one, and never sends it */
	n = put(m, n, 0, 3), n = put(m, n, 0, 5);	/* a window of 1 ms; version 0 */
	return n;
}

/* ---- where it goes ---- */

static int log2_up(int v)
{
	int n = 0;
	while (1 << n < v) n++;
	return n;
}

/* Format 1A, blocks side by side. Returns its bits. */
static int control_message(const struct cell *c, int rv, uint8_t bits[64])
{
	const struct sib_cell s = {.pci = c->pci, .nprb = c->prb, .ports = c->ports, .phich_res = c->phich};
	const int n = c->prb, l = c->blocks - 1, all = lte_size_1a(&s), place = l <= n / 2 ? n * l + c->first : n * (n - l) + n - 1 - c->first;
	uint8_t b[8] = {0};
	int at = put(b, 0, 1, 1);			/* 1A, */
	at = put(b, at, 0, 1);				/* side by side */
	at = put(b, at, (unsigned)place, log2_up(n * (n + 1) / 2));
	at = put(b, at, (unsigned)c->mcs, 5);
	at = put(b, at, 0, 3);				/* HARQ process and */
	at = put(b, at, 0, 1);				/* new data: mean nothing here */
	at = put(b, at, (unsigned)rv, 2);
	at = put(b, at, (unsigned)(c->column == 3), 2);
	for (int i = 0; i < all; i++) bits[i] = b[i / 8] >> (7 - i % 8) & 1;
	return all;
}

/* Symbols of the control region */
static int region(const struct cell *c) { return c->cfi + (c->prb <= 10); }

static int data_places(const struct cell *c)		/* in subframe 5, on the message's blocks */
{
	int n = 0;
	for (int l = region(c); l < 14; l++)
		for (int k = 12 * c->first; k < 12 * (c->first + c->blocks); k++) {
			bool free = !((l == 5 || l == 6) && k >= 6 * c->prb - 36 && k < 6 * c->prb + 36);
			for (int q = 0; q < c->ports; q++) {
				const int v = lte_crs_first(c->pci, q, 10 + l / 7, l % 7);
				free &= v < 0 || k % 6 != v;
			}
			n += free;
		}
	return n;
}

bool cell_plan(struct cell *c, int bits)
{
	const struct sib_cell s = {.pci = c->pci, .nprb = c->prb, .ports = c->ports, .phich_res = c->phich};
	static struct lte_regs regs;
	struct lte_grant g, best = {.tbs = 1 << 20};
	lte_regs(&s, 1, &regs);
	c->first = 0, c->blocks = 1, c->cce = 0;
	for (int m = 0; m <= 26; m++) for (int col = 2; col <= 3; col++) {
		const struct cell t = {.prb = c->prb, .ports = c->ports, .pci = c->pci, .blocks = 1, .mcs = m, .column = col};
		uint8_t b[64];
		control_message(&t, 0, b);
		if (lte_read_1a(&s, b, &g) && g.tbs >= bits && g.tbs < best.tbs) best = g, c->mcs = m, c->column = col;
	}
	if (best.tbs == 1 << 20) return false;
	c->bytes = best.tbs / 8;
	for (c->cfi = c->prb <= 10 ? 2 : regs.cce[1] >= 8 ? 2 : 3; region(c) < 3 && regs.cce[region(c) - 1] < 4; c->cfi++) ;	/* a fourth symbol, with 1.4 MHz: not here */
	c->level = regs.cce[region(c) - 1] >= 8 ? 8 : 4;
	if (regs.cce[region(c) - 1] < c->level) return false;
	while (c->blocks < c->prb && 2 * data_places(c) < 4 * (best.tbs + 24)) c->blocks++;	/* a quarter of what is sent would do */
	return 2 * data_places(c) > 5 * (best.tbs + 24) / 4;
}

/* ---- on the air ---- */

static float complex qpsk(int b0, int b1) { return ((b0 ? -1 : 1) + I * (b1 ? -1 : 1)) * (float)M_SQRT1_2; }

/* Two elements side by side belong together (36.211 6.3.4.3): which of the pair is this port's, and what. i: the pair's number */
static float complex by_two(int ports, int p, int i, const float complex d[2], int which)
{
	const float half = (float)M_SQRT1_2;
	const int a = ports == 4 ? i % 2 : 0, b = ports == 4 ? a + 2 : 1;
	if (ports == 1) return d[which];
	if (p == a) return half * d[which];
	if (p == b) return half * (which ? conjf(d[0]) : -conjf(d[1]));
	return 0;
}

static bool is_pilot(const struct cell *c, int slot, int l, int k)
{
	for (int q = 0; q < c->ports; q++) {
		const int v = lte_crs_first(c->pci, q, slot, l);
		if (v >= 0 && k % 6 == v) return true;
	}
	return false;
}

/* Bits onto a group of four places in the control region. pair: the number of its first pair in the channel */
static void four(const struct cell *c, int slot, int p, int reg, const uint8_t bits[8], float complex y[cell_symbols][cell_tones])
{
	const int nsc = 12 * c->prb, l = reg / nsc;
	int k = reg % nsc, at[4];
	for (int i = 0; i < 4; k++) {
		/* The first symbol leaves room for the pilots of two antennas, even if there is only one (36.211 6.2.4) */
		const struct cell two = {.pci = c->pci, .ports = c->ports < 2 ? 2 : c->ports};
		if (!is_pilot(&two, slot, l, k)) at[i++] = k;
	}
	for (int i = 0; i < 2; i++) {
		const float complex d[2] = {qpsk(bits[4 * i], bits[4 * i + 1]), qpsk(bits[4 * i + 2], bits[4 * i + 3])};
		for (int j = 0; j < 2; j++) y[l][at[2 * i + j]] = by_two(c->ports, p, i, d, j);
	}
}

static void control(const struct cell *c, int frame, int sf, int p, float complex y[cell_symbols][cell_tones])
{
	static const char size[3][33] = {"01101101101101101101101101101101", "10110110110110110110110110110110", "11011011011011011011011011011011"};
	const struct sib_cell s = {.pci = c->pci, .nprb = c->prb, .ports = c->ports, .phich_res = c->phich};
	static struct lte_regs regs;
	uint8_t gold[2 * 8 * 800], b[8];
	lte_regs(&s, 1, &regs);
	lte_gold((uint32_t)((sf + 1) * (2 * c->pci + 1) << 9) + (uint32_t)c->pci, gold, 32);
	for (int r = 0; r < 4; r++) {
		for (int i = 0; i < 8; i++) b[i] = (uint8_t)(size[c->cfi - 1][8 * r + i] == '1') ^ gold[8 * r + i];
		four(c, 2 * sf, p, regs.pcfich[r], b, y);
	}
	if (sf != 5 || frame % 2) return;
	/* SIB1's versions 0, 2, 3, 1 within 80 ms (36.321 5.3.1) */
	static const int version[4] = {0, 2, 3, 1};
	uint8_t bits[80], stream[240], index[240], d0[80], d1[80], d2[80], *d[3] = {d0, d1, d2};
	const int n = control_message(c, version[frame / 2 % 4], bits) + 16, e = 72 * c->level;
	const unsigned crc = lte_crc(bits, n - 16, 0x1021, 16) ^ to_all;
	for (int i = 0; i < 16; i++) bits[n - 16 + i] = crc >> (15 - i) & 1;
	lte_conv_encode(bits, n, d);
	const int all = lte_conv_order(n, stream, index);
	lte_gold((uint32_t)(sf << 9) + (uint32_t)c->pci, gold, 72 * regs.cce[region(c) - 1]);
	for (int i = 0; i < e; i += 8) {
		for (int j = 0; j < 8; j++) b[j] = d[stream[(i + j) % all]][index[(i + j) % all]] ^ gold[72 * c->cce + i + j];
		four(c, 2 * sf, p, regs.pdcch[region(c) - 1][9 * c->cce + i / 8], b, y);
	}
}

static void data(const struct cell *c, int frame, int p, float complex y[cell_symbols][cell_tones])
{
	static const int version[4] = {0, 2, 3, 1};
	static uint8_t bits[LTE_TURBO_MAX], coded[3 * (LTE_TURBO_MAX + 4)], gold[4 * 1200 * 14];
	static int32_t place[3 * (LTE_TURBO_MAX + 4)];
	const int n = 8 * c->bytes, k = lte_turbo_size(n + 24), filler = k - n - 24, many = 2 * data_places(c);
	memset(bits, 0, sizeof(bits));
	for (int i = 0; i < n; i++) bits[filler + i] = c->message[i / 8] >> (7 - i % 8) & 1;
	const uint32_t crc = lte_crc(bits + filler, n, 0x864cfb, 24);
	for (int i = 0; i < 24; i++) bits[filler + n + i] = crc >> (23 - i) & 1;
	lte_turbo_encode(bits, k, coded);
	const int all = lte_turbo_order(k, filler, version[frame / 2 % 4], place);
	lte_gold(((uint32_t)to_all << 14) + (5u << 9) + (uint32_t)c->pci, gold, many);
	int i = 0, last = 0, last_l = 0;
	for (int l = region(c); l < 14; l++)
		for (int t = 12 * c->first; t < 12 * (c->first + c->blocks); t++) {
			if (is_pilot(c, 10 + l / 7, l % 7, t) || ((l == 5 || l == 6) && t >= 6 * c->prb - 36 && t < 6 * c->prb + 36)) continue;
			if (i % 2) {
				float complex d[2];
				for (int j = 0; j < 2; j++) {
					const int at = 2 * (i - 1 + j);
					d[j] = qpsk(coded[place[at % all]] ^ gold[at], coded[place[(at + 1) % all]] ^ gold[at + 1]);
				}
				y[last_l][last] = by_two(c->ports, p, i / 2, d, 0), y[l][t] = by_two(c->ports, p, i / 2, d, 1);
			}
			last = t, last_l = l, i++;
		}
}

void cell_grid(const struct cell *c, int frame, int sf, int p, float complex y[cell_symbols][cell_tones])
{
	const int mid = 6 * c->prb - 36;
	memset(y, 0, sizeof(float complex[cell_symbols][cell_tones]));
	control(c, frame, sf, p, y);
	if (sf == 5 && frame % 2 == 0) data(c, frame, p, y);
	if (sf == 0) {
		static uint8_t e[1920], k[240], l[240];
		static const int widths[6] = {6, 15, 25, 50, 75, 100};
		unsigned w = 0;
		while (widths[w] != c->prb) w++;
		lte_pbch_encode(w << 21 | (unsigned)c->phich << 18 | (unsigned)(frame >> 2 & 255) << 10, c->ports, c->pci, e);		/* PHICH in one symbol */
		const int n = lte_pbch_res(c->pci, k, l);
		for (int i = 0; i < n; i += 2) {
			const uint8_t *b = e + 480 * (frame % 4) + 2 * i;
			const float complex d[2] = {qpsk(b[0], b[1]), qpsk(b[2], b[3])};
			for (int j = 0; j < 2; j++) y[7 + l[i + j]][mid + k[i + j]] = by_two(c->ports, p, i / 2, d, j);
		}
	}
	if (sf % 5 == 0 && p == 0) {
		int8_t s[62];
		cs_sss_values(c->pci / 3, c->pci % 3, sf == 5, s);
		for (int i = 0; i < 62; i++) {
			float re, im;
			cs_pss_value(c->pci % 3, i, &re, &im);
			y[6][mid + 5 + i] = re + I * im, y[5][mid + 5 + i] = s[i];
		}
	}
	for (int l = 0; l < 14; l++) {
		const int v = lte_crs_first(c->pci, p, 2 * sf + l / 7, l % 7);
		if (v < 0) continue;
		uint8_t b[440];
		lte_gold(1024u * (uint32_t)(7 * (2 * sf + l / 7 + 1) + l % 7 + 1) * (uint32_t)(2 * c->pci + 1) + (uint32_t)(2 * c->pci + 1), b, 440);
		for (int m = 0; m < 2 * c->prb; m++) y[l][v + 6 * m] = qpsk(b[2 * (110 - c->prb + m)], b[2 * (110 - c->prb + m) + 1]);
	}
}
