/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lte_gen: test snapshots. Synthesizes LTE downlinks tone by tone at the snapshot's own rate (no resampling), with CRS,
 * sync signals, PBCH, random data on everything else, two-path channels, a carrier offset and noise.
 *   lte_gen out.bin lo_MHz fs_Hz samples snaps noise_rms ppb seed  cell...
 *   cell: khz:pci:prb:ports:fdd|tdd:rms:sfn   (rms: of the whole cell, in the chip's units)
 *         khz:pci:prb:ports:test|burst|frozen|loop1600:rms:sfn   the test cell of tests/cell.c with nothing added: all of it; only its subframes 0 and 5; of
 *         these always those of frame 0, and of both only half; or only its first so many microseconds, again and again
 * As a library (build/lte_air.so), what a chip hears of one cell at any time: its frames are counted in the MIB, SIB1 comes from a file. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cell_search.h"
#include "lte.h"
#include "cell.h"

void cs_sss_values(int nid1, int nid2, int sf, int8_t d[62]);
#define TWO_PI 6.283185307179586

struct gen {
	int khz, pci, prb, ports, tdd, sfn;
	float rms;
	double t0;	/* us: where its frame starts */
	cf a[4], b[4];
	double tau[4];
	uint8_t pbch[1920];
	bool switches;	/* the sync signals come from the first two ports by turns, so the channel looks different every 5 ms */
	bool counts;	/* the MIB counts the frames, and its spare bits are in use, as in newer networks */
	const int8_t *sib1;	/* subframe 5 of the frames 0, 2, 4, 6 of 80 ms: port, symbol, tone, re and im in 1/70; 0: something else */
	const int8_t *busy;	/* the same message, but as the cell sends it in some of the 80 ms: elsewhere */
	double drift;	/* Hz: another station's clock, so its phase wanders from record to record */
	bool moves;
	int number;		/* the MIB's frame number / 4 in pbch */
	struct { int period, frame, subframe; const int8_t *grid; } sent[8];	/* the like in every so many frames */
	int nsent;
	const struct cell *own;	/* the test cell instead of all this; */
	bool burst, frozen;	/* only its subframes 0 and 5; always the same ones; */
	double loop;		/* us: only its first so many, again and again */
};

static uint64_t rs = 1;
static unsigned rnd(void)
{
	rs ^= rs << 13, rs ^= rs >> 7, rs ^= rs << 17;
	return (unsigned)(rs >> 32);
}
static float gauss(void)
{
	const float u = ((float)rnd() + 1) / 4294967297.0f, v = (float)rnd() / 4294967296.0f;
	return sqrtf(-2 * logf(u)) * cosf((float)TWO_PI * v);
}
static cf qpsk(unsigned b) { return ((b & 1 ? -1 : 1) + I * (b & 2 ? -1 : 1)) * (float)M_SQRT1_2; }

/* The symbol's subcarriers as the antenna sees them (all ports through their channels). False: nothing sent. */
static void mib_of(struct gen *g, int sfn)
{
	const int prbs[6] = {6, 15, 25, 50, 75, 100};
	unsigned bw = 0;
	while (bw < 5 && prbs[bw] != g->prb) bw++;
	g->number = sfn >> 2 & 255;
	lte_pbch_encode(bw << 21 | 2U << 18 | (unsigned)g->number << 10 | (g->counts ? 0x2c0U : 0), g->ports, g->pci, g->pbch);
}

/* The test cell's subcarriers, as the antenna sees them */
static bool own_grid(const struct gen *g, int frame, int slot, int l, cf *y)
{
	static cf at[4][cell_symbols][cell_tones];
	static const struct cell *of;
	static int now = -1;
	const int sf = slot / 2, nsc = 12 * g->prb;
	if ((g->burst || g->frozen) && sf % 5) return false;
	if (g->frozen) {
		const int at = 7 * (slot % 2) + l;
		if (sf ? at > 6 : at < 5 || at > 11) return false;
		frame = 0;
	}
	if (of != g->own || now != 10 * frame + sf) {
		for (int p = 0; p < g->ports; p++) cell_grid(g->own, frame, sf, p, at[p]);
		of = g->own, now = 10 * frame + sf;
	}
	memset(y, 0, sizeof(cf) * (size_t)nsc);
	for (int p = 0; p < g->ports; p++) for (int k = 0; k < nsc; k++) {
		const float f = (k < nsc / 2 ? k - nsc / 2 : k - nsc / 2 + 1) * 15000.0f;
		if (at[p][7 * (slot % 2) + l][k] != 0) y[k] += at[p][7 * (slot % 2) + l][k] * (g->a[p] + g->b[p] * cexpf(-I * (float)(TWO_PI * f * g->tau[p] * 1e-6)));
	}
	return true;
}

static bool grid(struct gen *g, int frame, int slot, int l, cf *y)
{
	if (g->own) return own_grid(g, frame, slot, l, y);
	if (g->counts && (frame >> 2 & 255) != g->number) mib_of(g, frame);
	const int nsc = 12 * g->prb, mid = nsc / 2 - 36, sf = slot / 2;
	if (g->tdd) { /* configuration 1: D S U U D D S U U D; DwPTS of 10 symbols */
		const char t = "DSUUDDSUUD"[sf];
		if (t == 'U' || (t == 'S' && 7 * (slot % 2) + l >= 10)) return false;
	}
	static uint8_t c[1920], rk[240], rl[240];
	(void)c;
	cf crs[220];
	uint8_t bits[440];
	const uint32_t ci = 1024U * (uint32_t)(7 * (slot + 1) + l + 1) * (uint32_t)(2 * g->pci + 1) + (uint32_t)(2 * g->pci + 1);
	lte_gold(ci, bits, 440);
	for (int m = 0; m < 220; m++) crs[m] = qpsk(bits[2 * m] | bits[2 * m + 1] << 1);
	const int pbch = slot == 1 && l < 4;
	const int nre = pbch ? lte_pbch_res(g->pci, rk, rl) : 0;
	const bool pss = g->tdd ? (slot == 2 || slot == 12) && l == 2 : (slot == 0 || slot == 10) && l == 6;
	const bool sss = g->tdd ? (slot == 1 || slot == 11) && l == 6 : (slot == 0 || slot == 10) && l == 5;
	int8_t sv[62];
	if (sss) cs_sss_values(g->pci / 3, g->pci % 3, slot >= 10, sv);
	memset(y, 0, sizeof(cf) * (size_t)nsc);
	for (int p = 0; p < g->ports; p++) {
		static cf x[1200];
		for (int k = 0; k < nsc; k++) x[k] = qpsk(rnd()) / sqrtf((float)g->ports);
		const int8_t *const now = g->busy && ((unsigned)(frame / 8) * 2654435761u >> 31) ? g->busy : g->sib1;
		const int8_t *v = now && sf == 5 && frame % 2 == 0 ? now + (frame % 8 / 2 * g->ports) * 14 * nsc * 2 : NULL;
		for (int i = 0; i < g->nsent; i++)
			if (sf == g->sent[i].subframe && frame % g->sent[i].period == g->sent[i].frame) v = g->sent[i].grid;
		if (v) {
			v += (7 * (slot % 2) + l) * nsc * 2;
			for (int k = 0; k < nsc; k++) {
				bool any = false;
				for (int q = 0; q < g->ports; q++) any |= v[2 * (14 * nsc * q + k)] || v[2 * (14 * nsc * q + k) + 1];
				if (any) x[k] = (v[2 * (14 * nsc * p + k)] + I * v[2 * (14 * nsc * p + k) + 1]) / 70.0f;
			}
		}
		if (pbch) {
			for (int k = 0; k < 72; k++) x[mid + k] = 0;
			for (int i = 0; i < nre; i += 2) {
				if (rl[i] != l) continue;
				const uint8_t *e = g->pbch + 480 * (frame % 4) + 2 * i;
				const cf d0 = qpsk(e[0] | e[1] << 1), d1 = qpsk(e[2] | e[3] << 1);
				cf u0 = 0, u1 = 0;	/* 36.211 6.3.4: on the two elements */
				if (g->ports == 1) u0 = d0, u1 = d1;
				else {
					const int first = g->ports == 4 ? i / 2 % 2 : 0, second = g->ports == 4 ? first + 2 : 1;
					if (p == first) u0 = d0 * (float)M_SQRT1_2, u1 = d1 * (float)M_SQRT1_2;
					if (p == second) u0 = -conjf(d1) * (float)M_SQRT1_2, u1 = conjf(d0) * (float)M_SQRT1_2;
				}
				x[mid + rk[i]] = u0, x[mid + rk[i + 1]] = u1;
			}
		}
		if (pss || sss) {
			for (int k = 0; k < 72; k++) x[mid + k] = 0;
			for (int n = 0; n < 62 && p == (g->switches ? (2 * frame + slot / 10) & 1 : 0); n++) {
				float re = 0, im = 0;
				if (pss) cs_pss_value(g->pci % 3, n, &re, &im);
				else re = sv[n];
				x[mid + 5 + n] = re + I * im;
			}
		}
		for (int q = 0; q < g->ports; q++) { /* a port's CRS places are empty on the others */
			const int v = lte_crs_first(g->pci, q, slot, l);
			if (v < 0) continue;
			for (int m = 0; m < 2 * g->prb; m++) x[v + 6 * m] = q == p ? crs[110 - g->prb + m] : 0;
		}
		for (int k = 0; k < nsc; k++) {
			const float f = (k < nsc / 2 ? k - nsc / 2 : k - nsc / 2 + 1) * 15000.0f;
			y[k] += x[k] * (g->a[p] + g->b[p] * cexpf(-I * (float)(TWO_PI * f * g->tau[p] * 1e-6)));
		}
	}
	return true;
}

static void add(struct gen *g, double start_us, double lo_hz, double ppb, cf *out, int n, double fs)
{
	if (g->loop) {
		/* From one repetition to the next; the carrier runs on, what is on it begins anew */
		struct gen once = *g;
		once.loop = 0;
		const double t = start_us - g->t0;
		for (double from = floor(t / g->loop) * g->loop; from < t + n / fs * 1e6; from += g->loop) {
			int a = (int)ceil((from - t) * 1e-6 * fs), b = (int)ceil((from + g->loop - t) * 1e-6 * fs);
			if (a < 0) a = 0;
			if (b > n) b = n;
			if (a >= b) continue;
			const double carrier = g->khz * 1e3 * (1 + ppb * 1e-9) - lo_hz;
			cf *part = calloc((size_t)(b - a), sizeof(cf)), turn = (cf)cexp(I * TWO_PI * fmod(carrier * (a / fs), 1));
			add(&once, t + a / fs * 1e6 - from + g->t0, lo_hz, ppb, part, b - a, fs);
			for (int i = a; i < b; i++) out[i] += part[i - a] * turn;
			free(part);
		}
		return;
	}
	const int nsc = 12 * g->prb;
	const double carrier = g->khz * 1e3 * (1 + ppb * 1e-9) - lo_hz;
	const float scale = g->rms / sqrtf((float)nsc);
	static cf y[1200];
	const double t_first = start_us - g->t0;
	for (int s = (int)floor(t_first / 500) - 1; 500.0 * s < t_first + n / fs * 1e6; s++) {
		const int frame = (int)floor(s / 20.0), slot = s - 20 * frame;
		for (int l = 0; l < 7; l++) {
			const double useful = 500.0 * s + sym_us(0, l), a_us = useful - (l ? 144 : 160) / 30.72, b_us = useful + 66.6667;
			int a = (int)ceil((a_us - t_first) * 1e-6 * fs), b = (int)ceil((b_us - t_first) * 1e-6 * fs);
			if (a < 0) a = 0;
			if (b > n) b = n;
			if (a >= b || !grid(g, frame + 1024 + g->sfn, slot, l, y)) continue;
			for (int k = 0; k < nsc; k++) {
				const double f = (k < nsc / 2 ? k - nsc / 2 : k - nsc / 2 + 1) * 15000.0 * (1 + ppb * 1e-9);
				const double t = (a / fs) + (t_first - useful) * 1e-6;
				cf r = y[k] * scale * (cf)cexp(I * TWO_PI * (f * t + carrier * (a / fs)));
				cf step = (cf)cexp(I * TWO_PI * (f + carrier) / fs * 8), q[8];
				for (int j = 0; j < 8; j++) q[j] = r * (cf)cexp(I * TWO_PI * (f + carrier) / fs * j);
				int i = a;
				for (; i + 8 <= b; i += 8)
					for (int j = 0; j < 8; j++) out[i + j] += q[j], q[j] *= step;
				for (int j = 0; i + j < b; j++) out[i + j] += q[j];
			}
		}
	}
}

/* ---- the library ---- */
static struct gen air;

static void new_channel(void)
{
	for (int p = 0; p < 4; p++) {
		air.a[p] = 0.9f * cexpf(I * (float)TWO_PI * (float)(rnd() % 1000) / 1000.0f);
		air.b[p] = 0.4f * cexpf(I * (float)TWO_PI * (float)(rnd() % 1000) / 1000.0f);
		air.tau[p] = 0.1 + (rnd() % 700) / 1000.0;
	}
}

void air_open(int khz, int pci, int prb, int ports, int sfn, const int8_t *sib1, int seed)
{
	rs = (uint64_t)seed * 0x9E3779B97F4A7C15ULL + 1;
	air = (struct gen){.khz = khz, .pci = pci, .prb = prb, .ports = ports, .sfn = sfn, .rms = 1, .counts = true, .sib1 = sib1, .number = -1};
	new_channel();			/* the chip stands still: one for all time */
}

/* The test cell instead; its message says area 1, cell 257 */
bool air_test_cell(bool burst, bool frozen, double loop)
{
	static struct cell c;
	c = (struct cell){.pci = air.pci, .prb = air.prb, .ports = air.ports};
	air.own = &c, air.burst = burst, air.frozen = frozen, air.loop = loop;
	return cell_plan(&c, cell_sib1(c.message, 1, 257, 7));
}
void air_switches(void) { air.switches = true; }
void air_busy(const int8_t *sib1) { air.busy = sib1; }
void air_drifts(double hz) { air.drift = hz; }
void air_moves(void) { air.moves = true; }	/* on the way: another channel for every record */

/* The cell also sends this in a subframe of every so many frames */
void air_sends(int period, int frame, int subframe, const int8_t *grid)
{
	air.sent[air.nsent].period = period, air.sent[air.nsent].frame = frame;
	air.sent[air.nsent].subframe = subframe, air.sent[air.nsent++].grid = grid;
}

/* n of the small chip's words from t_us after the cell's frame sfn began; cell and noise: rms; ppb: the carrier against the oscillator */
void air_record(double t_us, double lo_hz, double fs, double ppb, float cell, float noise, int n, uint32_t *out)
{
	cf *x = calloc((size_t)n, sizeof(cf));
	air.rms = cell;
	if (air.moves) new_channel();
	const cf turn = (cf)cexp(I * TWO_PI * fmod(air.drift * t_us * 1e-6, 1));
	if (cell > 0) add(&air, t_us, lo_hz, ppb, x, n, fs);
	for (int i = 0; i < n; i++) {
		const cf v = x[i] * turn + noise * (float)M_SQRT1_2 * (gauss() + I * gauss());
		const int re = (int)lroundf(crealf(v) + 30), im = (int)lroundf(-cimagf(v) + 20);
		out[i] = 0x84000000U | (uint32_t)(re & 0x1fff) << 13 | (uint32_t)(im & 0x1fff);
	}
	free(x);
}

int main(int argc, char **argv)
{
	if (argc < 9) return fprintf(stderr, "usage: see the top of lte_gen.c\n"), 2;
	const double lo = atof(argv[2]) * 1e6, fs = atof(argv[3]), ppb = atof(argv[7]);
	const uint32_t n = (uint32_t)atoi(argv[4]), snaps = (uint32_t)atoi(argv[5]);
	const float noise = (float)atof(argv[6]);
	rs = (uint64_t)atoll(argv[8]) * 0x9E3779B97F4A7C15ULL + 1;
	struct gen g[16];
	const int cells = argc - 9;
	for (int i = 0; i < cells && i < 16; i++) {
		char duplex[12];
		memset(&g[i], 0, sizeof(g[i]));
		if (sscanf(argv[9 + i], "%d:%d:%d:%d:%11[^:]:%f:%d", &g[i].khz, &g[i].pci, &g[i].prb, &g[i].ports, duplex, &g[i].rms,
			   &g[i].sfn) != 7)
			return fprintf(stderr, "bad cell %s\n", argv[9 + i]), 2;
		g[i].tdd = !strcmp(duplex, "tdd");
		static struct cell own[16];
		if (!strcmp(duplex, "test") || !strcmp(duplex, "burst") || !strcmp(duplex, "frozen") || !strncmp(duplex, "loop", 4)) {
			own[i] = (struct cell){.pci = g[i].pci, .prb = g[i].prb, .ports = g[i].ports};
			if (!cell_plan(&own[i], cell_sib1(own[i].message, 1, 257, 7))) return fprintf(stderr, "no place for the message\n"), 2;
			g[i].own = &own[i], g[i].burst = duplex[0] == 'b', g[i].frozen = duplex[0] == 'f', g[i].loop = duplex[0] == 'l' ? atof(duplex + 4) : 0;
		}
		g[i].t0 = (double)(rnd() % 40000);
		mib_of(&g[i], g[i].sfn);
	}
	FILE *f = fopen(argv[1], "wb");
	if (!f) return perror(argv[1]), 1;
	struct { char magic[8]; uint32_t n, snaps; double lo, fs; } h = {"P5LTE1", n, snaps, lo, fs};
	fwrite(&h, sizeof(h), 1, f);
	cf *x = malloc(sizeof(cf) * n);
	int16_t *w = malloc(4 * n);
	for (uint32_t s = 0; s < snaps; s++) {
		for (uint32_t i = 0; i < n; i++) x[i] = noise * (float)M_SQRT1_2 * (gauss() + I * gauss());
		for (int i = 0; i < cells && i < 16; i++) {
			for (int p = 0; p < 4; p++) { /* a new channel for every snapshot; 0.3 to 1 us between the two paths */
				const cf one = cexpf(I * (float)TWO_PI * (float)(rnd() % 1000) / 1000.0f);
				g[i].a[p] = 0.9f * one;
				g[i].b[p] = 0.4f * cexpf(I * (float)TWO_PI * (float)(rnd() % 1000) / 1000.0f);
				g[i].tau[p] = 0.3 + (rnd() % 700) / 1000.0;
			}
			const double start = (double)(rnd() % 40000000) / 1000.0;
			if (getenv("LTE_GEN_TRUTH")) /* where the first frame boundary at or after the snapshot's start is */
				printf("%u %d %.3f\n", s, i, ceil((start - g[i].t0) / 1e4) * 1e4 - (start - g[i].t0));
			add(&g[i], start, lo, ppb, x, (int)n, fs);
		}
		for (uint32_t i = 0; i < n; i++) { /* the chip's mirrored spectrum: Q upside down; and a DC offset */
			w[2 * i] = (int16_t)lroundf(fmaxf(-2048, fminf(2047, crealf(x[i]) + 9)));
			w[2 * i + 1] = (int16_t)lroundf(fmaxf(-2048, fminf(2047, -cimagf(x[i]) - 5)));
		}
		fwrite(w, 4, n, f);
	}
	return fclose(f) ? 1 : 0;
}
