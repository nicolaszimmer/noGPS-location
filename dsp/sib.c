/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* System information (SIB1 in subframe 5, the others in any) out of one subframe: channel estimate, PCFICH, PDCCH with the
 * SI-RNTI, PDSCH. 36.211 6, 36.212 5.3, 36.213 7.1. Any width, 1, 2 or 4 ports, normal cyclic prefix, FDD and TDD. The
 * parts that need no signal are in grant.c. */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "grant.h"
#include "lte.h"

#define TWO_PI 6.283185307179586
enum { max_sc = 1200, si_rnti = 0xffff };

/* ---- the subframe's resource elements, computed when asked for ---- */
struct sf {
	const struct sib_cell *c;
	int nsc;
	int slot;		/* its first one, 0..18 */
	cf z[14][2048];		/* a symbol's samples, the carrier removed */
	int n;			/* samples of a symbol */
	double start[14];	/* the first one's time from the useful start, in s */
	double ts;
	cf y[14][max_sc];
	bool have[14][max_sc];
	cf h[4][max_sc];	/* per port, at the time of symbol 0 */
	float turn;		/* rad per symbol, the offset left over */
	float noise;		/* per resource element */
};

static bool sf_open(struct sf *f, const struct snap *s, double t0_us, double f_hz)
{
	f->ts = 1.0 / s->fs;
	f->n = (int)floor(s->fs / 15000.0 + 0.5);
	if (f->n > 2048) return false;
	const cf turn8 = (cf)cexp(-I * TWO_PI * f_hz * f->ts * 8);
	for (int l = 0; l < 14; l++) {
		const double t = (t0_us + sym_us(l / 7, l % 7)) * 1e-6;
		const int a = (int)ceil((t - 1e-6) * s->fs);	/* 1 us early, inside the cyclic prefix */
		if (a < 0 || a + f->n > s->n) return false;
		f->start[l] = a * f->ts - t;
		cf p[8];
		for (int j = 0; j < 8; j++) p[j] = (cf)cexp(-I * TWO_PI * fmod(f_hz * (a + j) * f->ts, 1.0));
		int i = 0;
		for (; i + 8 <= f->n; i += 8)
			for (int j = 0; j < 8; j++) f->z[l][i + j] = s->x[a + i + j] * p[j], p[j] *= turn8;
		for (int j = 0; i < f->n; i++, j++) f->z[l][i] = s->x[a + i] * p[j];
	}
	memset(f->have, 0, sizeof(f->have));
	return true;
}

static float sc_pos(const struct sf *f, int k) { return (float)(k < f->nsc / 2 ? k - f->nsc / 2 : k - f->nsc / 2 + 1); }

static cf re_at(struct sf *f, int l, int k)
{
	if (f->have[l][k]) return f->y[l][k];
	const double w = -TWO_PI * 15000.0 * sc_pos(f, k);
	const cf step = (cf)cexp(I * w * f->ts * 8);
	float pr[8], pi[8], sr[8] = {0}, si[8] = {0};
	for (int j = 0; j < 8; j++) {
		const cf p = (cf)cexp(I * w * (f->start[l] + j * f->ts));
		pr[j] = crealf(p), pi[j] = cimagf(p);
	}
	const float tr = crealf(step), ti = cimagf(step);
	const float *z = (const float *)f->z[l];
	int i = 0;
	for (; i + 8 <= f->n; i += 8)
		for (int j = 0; j < 8; j++) {
			const float a = z[2 * (i + j)], b = z[2 * (i + j) + 1], q = pr[j];
			sr[j] += a * pr[j] - b * pi[j];
			si[j] += a * pi[j] + b * pr[j];
			pr[j] = q * tr - pi[j] * ti;
			pi[j] = q * ti + pi[j] * tr;
		}
	for (int j = 0; i < f->n; i++, j++) {
		sr[j] += z[2 * i] * pr[j] - z[2 * i + 1] * pi[j];
		si[j] += z[2 * i] * pi[j] + z[2 * i + 1] * pr[j];
	}
	cf sum = 0;
	for (int j = 0; j < 8; j++) sum += sr[j] + I * si[j];
	f->have[l][k] = true;
	return f->y[l][k] = sum / (float)f->n;
}

/* The CRS on the whole width: 2 nprb values. */
static void crs(const struct sib_cell *c, int ns, int l, cf *r)
{
	uint8_t g[440];
	lte_gold(1024U * (uint32_t)(7 * (ns + 1) + l + 1) * (uint32_t)(2 * c->pci + 1) + (uint32_t)(2 * c->pci + 1), g, 440);
	for (int m = 0; m < 2 * c->nprb; m++) {
		const int i = 2 * (110 - c->nprb + m);
		r[m] = ((1 - 2 * g[i]) + I * (1 - 2 * g[i + 1])) * (float)M_SQRT1_2;
	}
}

static bool is_crs(const struct sf *f, int l, int k)
{
	for (int p = 0; p < f->c->ports; p++)
		if (lte_crs_first(f->c->pci, p, f->slot + l / 7, l % 7) == k % 6) return true;
	return false;
}

/* Every port's channel from the CRS of the whole subframe, as one that does not change but for a common turn. */
static void estimate(struct sf *f)
{
	const struct sib_cell *c = f->c;
	static cf p[4][4][200];		/* port, one of its up to 4 symbols, pilot */
	int sym[4][4], first[4][4], count[4] = {0};
	for (int port = 0; port < c->ports; port++)
		for (int l = 0; l < 14; l++) {
			const int v = lte_crs_first(c->pci, port, f->slot + l / 7, l % 7);
			if (v < 0) continue;
			cf r[200];
			crs(c, f->slot + l / 7, l % 7, r);
			const int j = count[port]++;
			sym[port][j] = l, first[port][j] = v;
			for (int m = 0; m < 2 * c->nprb; m++) p[port][j][m] = re_at(f, l, v + 6 * m) * conjf(r[m]);
		}
	/* The turn: the same tones seven symbols later. The delay: neighbours 6 tones apart. */
	cf turn = 0, slope = 0;
	for (int port = 0; port < (c->ports > 1 ? 2 : 1); port++)
		for (int j = 0; j < 4; j++)
			for (int m = 0; m < 2 * c->nprb; m++) {
				if (j < 2) turn += conjf(p[port][j][m]) * p[port][j + 2][m];
				if (m && m != c->nprb) slope += p[port][j][m] * conjf(p[port][j][m - 1]);
			}
	f->turn = cargf(turn) / 7.0f;
	const float a = cargf(slope) / 6.0f;
	/* Pilots of all symbols together lie 3 tones apart: average, then smooth over +-9 tones. */
	double err = 0, power = 0;
	int nerr = 0;
	for (int port = 0; port < c->ports; port++) {
		static cf row[2 * 200 + 2];	/* tone first + 3 i */
		const int base = first[port][0] % 3, n = f->nsc / 3;
		memset(row, 0, sizeof(row));
		static int hits[2 * 200 + 2];
		memset(hits, 0, sizeof(hits));
		for (int j = 0; j < count[port]; j++)
			for (int m = 0; m < 2 * c->nprb; m++) {
				const int k = first[port][j] + 6 * m, i = (k - base) / 3;
				row[i] += p[port][j][m] * cexpf(-I * (a * sc_pos(f, k) + f->turn * (float)sym[port][j]));
				hits[i]++;
			}
		for (int i = 0; i < n; i++)
			if (hits[i]) row[i] /= (float)hits[i];
		for (int k = 0; k < f->nsc; k++) {
			cf sum = 0;
			float w = 0;
			const int mid = (k - base) / 3;
			for (int i = mid - 4; i <= mid + 4; i++) {
				if (i < 0 || i >= n || !hits[i]) continue;
				const float g = 10.5f - fabsf((float)(base + 3 * i - k));
				if (g <= 0) continue;
				sum += g * row[i], w += g;
			}
			f->h[port][k] = w > 0 ? sum / w * cexpf(I * a * sc_pos(f, k)) : 0;
		}
		for (int j = 0; j < count[port]; j++)
			for (int m = 0; m < 2 * c->nprb; m++) {
				const int k = first[port][j] + 6 * m;
				const cf d = p[port][j][m] - f->h[port][k] * cexpf(I * f->turn * (float)sym[port][j]);
				err += crealf(d * conjf(d)), power += crealf(f->h[port][k] * conjf(f->h[port][k]));
				nerr++;
			}
	}
	f->noise = (float)(err / nerr) + 1e-9f;
	f->noise *= 1.15f;	/* the estimate has followed the noise a little */
	(void)power;
}

/* Two resource elements with two QPSK symbols, sent from the ports in turns (36.211 6.3.4.3): 4 soft bits. */
static void pair(struct sf *f, int l, int k0, int k1, int group, float *soft)
{
	const cf back = cexpf(-I * f->turn * (float)l), r0 = re_at(f, l, k0) * back, r1 = re_at(f, l, k1) * back;
	cf x0, x1;
	if (f->c->ports == 1) {
		x0 = conjf(f->h[0][k0]) * r0, x1 = conjf(f->h[0][k1]) * r1;
	} else {
		const int a = f->c->ports == 4 ? group % 2 : 0, b = f->c->ports == 4 ? a + 2 : 1;
		const cf ha = (f->h[a][k0] + f->h[a][k1]) * 0.5f, hb = (f->h[b][k0] + f->h[b][k1]) * 0.5f;
		x0 = conjf(ha) * r0 + hb * conjf(r1);
		x1 = conjf(ha) * r1 - hb * conjf(r0);
	}
	const float g = 1.0f / f->noise;
	soft[0] = crealf(x0) * g, soft[1] = cimagf(x0) * g, soft[2] = crealf(x1) * g, soft[3] = cimagf(x1) * g;
}

/* ---- the control region ---- */
/* A REG's 8 soft bits. */
static void reg_bits(struct sf *f, int reg, float soft[8])
{
	const int l = reg / f->nsc, k = reg % f->nsc;
	const bool wide = l == 0 || (l == 1 && f->c->ports == 4);
	int t[4], n = 0;
	for (int i = 0; n < 4; i++)
		if (!wide || (k + i) % 3 != f->c->pci % 3) t[n++] = k + i;
	pair(f, l, t[0], t[1], 0, soft);
	pair(f, l, t[2], t[3], 1, soft + 4);
}

/* The size of the control region, most likely first; returns how sure (1: all bits agree). */
static float pcfich(struct sf *f, const struct lte_regs *r, int order[3])
{
	uint8_t g[32];
	float soft[32], sum = 1e-9f, score[3] = {0};
	lte_gold((uint32_t)(f->slot / 2 + 1) * (uint32_t)(2 * f->c->pci + 1) * 512U + (uint32_t)f->c->pci, g, 32);
	for (int i = 0; i < 4; i++) reg_bits(f, r->pcfich[i], soft + 8 * i);
	for (int i = 0; i < 32; i++) {
		const float v = g[i] ? -soft[i] : soft[i];
		sum += fabsf(v);
		for (int cfi = 0; cfi < 3; cfi++) score[cfi] += i % 3 == cfi ? v : -v;	/* 011.., 101.., 110.. */
	}
	for (int i = 0; i < 3; i++) order[i] = i;
	for (int i = 0; i < 2; i++)
		for (int j = 0; j < 2; j++)
			if (score[order[j]] < score[order[j + 1]]) {
				const int t = order[j];
				order[j] = order[j + 1], order[j + 1] = t;
			}
	return score[order[0]] / sum;
}

/* A control message of n bits for the SI-RNTI on level CCEs from cce. */
static bool dci(struct sf *f, const struct lte_regs *r, int cfi, int cce, int level, int n, uint8_t *bits)
{
	static uint8_t gold[72 * 16];
	static uint32_t gold_of = -1U;
	const uint32_t of = (uint32_t)(f->slot / 2) * 512U + (uint32_t)f->c->pci;
	if (gold_of != of) lte_gold(of, gold, 72 * 16), gold_of = of;
	const int len = n + 16;
	uint8_t st[3 * LTE_CONV_MAX], ix[3 * LTE_CONV_MAX], got[LTE_CONV_MAX];
	float llr[3][LTE_CONV_MAX] = {{0}};
	const int order = lte_conv_order(len, st, ix);
	for (int i = 0; i < 9 * level; i++) {
		float soft[8];
		reg_bits(f, r->pdcch[cfi - 1][9 * cce + i], soft);
		for (int j = 0; j < 8; j++) {
			const int e = (8 * i + j) % order;
			llr[st[e]][ix[e]] += gold[72 * cce + 8 * i + j] ? -soft[j] : soft[j];
		}
	}
	const float *const streams[3] = {llr[0], llr[1], llr[2]};
	lte_conv_decode(streams, len, got);
	uint32_t crc = lte_crc(got, n, 0x1021, 16) ^ si_rnti;
	for (int i = 0; i < 16; i++)
		if (got[n + i] != (crc >> (15 - i) & 1U)) return false;
	memcpy(bits, got, (size_t)n);
	return true;
}

/* ---- the message ---- */
/* Its soft bits in the order they were sent; how many. */
static int pdsch_bits(struct sf *f, const struct lte_grant *g, int first, float *soft, int max)
{
	const struct sib_cell *c = f->c;
	const int mid = f->nsc / 2 - 36;
	static uint8_t gold[2 * 12 * 100 * 14];
	int n = 0, group = 0;
	for (int l = first; l < 14; l++) {
		const bool sync = f->slot % 10 == 0 && (c->tdd ? l == 13 : l == 5 || l == 6), mib = f->slot == 0 && l >= 7 && l < 11;
		int k0 = -1;
		for (int k = 0; k < f->nsc; k++) {
			if (!g->prb[l / 7][k / 12]) k += 11 - k % 12;
			else if (!is_crs(f, l, k) && !((sync || mib) && k >= mid && k < mid + 72)) {
				if (k0 < 0) k0 = k;
				else {
					if (n + 4 > max) return n;
					pair(f, l, k0, k, group++, soft + n);
					n += 4, k0 = -1;
				}
			}
		}
	}
	lte_gold((uint32_t)si_rnti << 14 | (uint32_t)(f->slot / 2) << 9 | (uint32_t)c->pci, gold, n);
	for (int i = 0; i < n; i++)
		if (gold[i]) soft[i] = -soft[i];
	return n;
}

static int message(const float *d, int tbs, uint8_t *msg)
{
	static uint8_t c[LTE_TURBO_MAX];
	const int k = lte_turbo_size(tbs + 24), filler = k - tbs - 24;
	if (!lte_turbo_decode(d, k, filler, c)) return 0;
	memset(msg, 0, (size_t)(tbs / 8));
	for (int i = 0; i < tbs; i++) msg[i / 8] |= (uint8_t)(c[filler + i] << (7 - i % 8));
	return tbs / 8;
}

static int pdsch(struct sf *f, const struct lte_grant *g, int first, struct sib_soft *soft, struct sib_trace *trace, uint8_t *msg)
{
	static float e[2 * 12 * 100 * 14], d[3 * (LTE_TURBO_MAX + 4)];
	static int32_t place[3 * (LTE_TURBO_MAX + 4)];
	const int k = lte_turbo_size(g->tbs + 24);
	if (k < 0) return 0;
	const int filler = k - g->tbs - 24, n = pdsch_bits(f, g, first, e, (int)(sizeof(e) / sizeof(*e)));
	static const int rvs[4] = {0, 2, 3, 1};
	for (int t = 0; t < (g->rv < 0 ? 4 : 1); t++) {
		const int m = lte_turbo_order(k, filler, g->rv < 0 ? rvs[t] : g->rv, place);
		memset(d, 0, sizeof(d));
		for (int i = 0; i < n; i++) d[place[i % m]] += e[i];
		const int len = message(d, g->tbs, msg);
		if (len) return len;
	}
	if (g->rv < 0 || !soft) return 0;
	/* The network repeats the message with other parts of the code: add up. */
	int j = 0;
	while (j < 3 && soft->of[j].tbs && soft->of[j].tbs != g->tbs) j++;
	if (j == 3) return 0;
	soft->of[j].tbs = g->tbs;
	for (int i = 0; i < 3 * (k + 4); i++) soft->of[j].d[i] += d[i];
	if (++soft->of[j].times < 2) return 0;
	const int len = message(soft->of[j].d, g->tbs, msg);
	if (len) trace->combined = soft->of[j].times;
	return len;
}

int lte_sib(const struct snap *s, double t0_us, int subframe, double f_hz, const struct sib_cell *c, struct sib_soft *soft,
	    struct sib_trace *trace, uint8_t msg[280])
{
	static struct sf f;
	f.c = c;
	f.slot = 2 * subframe;
	f.nsc = 12 * c->nprb;
	if (!sf_open(&f, s, t0_us, f_hz)) return 0;
	estimate(&f);
	trace->tried++;
	float power = 0;
	for (int p = 0; p < c->ports; p++)
		for (int k = 0; k < f.nsc; k++) power += crealf(f.h[p][k] * conjf(f.h[p][k]));
	trace->snr_db = fmaxf(trace->snr_db, 10 * log10f(power / (float)f.nsc / f.noise));

	const int na = lte_size_1a(c), nc = lte_size_1c(c);
	for (int mi = 0; mi <= 2; mi++) {
		if (!c->tdd && mi != 1) continue;
		static struct lte_regs r;
		int order[3];
		lte_regs(c, mi, &r);
		trace->pcfich = fmaxf(trace->pcfich, pcfich(&f, &r, order));
		for (int i = 0; i < 3; i++) {
			const int cfi = order[i] + 1, control = cfi + (c->nprb <= 10);
			if (control > 3) continue;	/* a fourth symbol only with 1.4 MHz; not supported */
			for (int level = 8; level >= 4; level /= 2)
				for (int cce = 0; cce < 16 && cce + level <= r.cce[control - 1]; cce += level) {
					uint8_t bits[LTE_CONV_MAX];
					struct lte_grant g;
					bool found = dci(&f, &r, control, cce, level, na, bits) && lte_read_1a(c, bits, &g);
					if (!found) found = dci(&f, &r, control, cce, level, nc, bits) && lte_read_1c(c, bits, &g);
					if (!found) continue;
					trace->dci++;
					const int len = pdsch(&f, &g, control, soft, trace, msg);
					if (len) return len;
				}
		}
	}
	return 0;
}

float lte_pilots(const struct snap *s, double t0_us, int subframe, double f_hz, const struct sib_cell *c)
{
	static struct sf f;
	f.c = c;
	f.slot = 2 * subframe;
	f.nsc = 12 * c->nprb;
	if (!sf_open(&f, s, t0_us, f_hz)) return 0;
	cf like = 0;		/* neighbours have nearly the same channel, turned by the delay */
	float power = 1e-20f;
	for (int port = 0; port < (c->ports > 1 ? 2 : 1); port++)
		for (int l = 0; l < 14; l++) {
			const int first = lte_crs_first(c->pci, port, f.slot + l / 7, l % 7);
			if (first < 0) continue;
			cf r[200], last = 0;
			crs(c, f.slot + l / 7, l % 7, r);
			for (int m = 0; m < 2 * c->nprb; m++) {
				const cf h = re_at(&f, l, first + 6 * m) * conjf(r[m]);
				if (m != c->nprb) like += h * conjf(last);	/* not across the empty tone in the middle */
				power += crealf(h * conjf(h));
				last = h;
			}
		}
	return cabsf(like) / power;
}

float lte_sib_left(const struct snap *s, double t0_us, const struct sib_cell *c)
{
	static struct sf f;
	f.c = c;
	f.slot = 10;
	f.nsc = 12 * c->nprb;
	if (!sf_open(&f, s, t0_us, 0)) return 0;
	estimate(&f);
	float top = 0;
	for (int b = 0; b < c->nprb; b++) {
		float sum = 0, channel = 1e-20f;
		int n = 0;
		for (int l = 3; l < 14; l++)
			for (int k = 12 * b; k < 12 * b + 12 && l != 5 && l != 6; k++) {
				if (is_crs(&f, l, k)) continue;
				const cf y = re_at(&f, l, k);
				sum += crealf(y * conjf(y)) - f.noise, n++;
				for (int p = 0; p < (c->ports > 1 ? 2 : 1); p++) channel += crealf(f.h[p][k] * conjf(f.h[p][k]));
			}
		if (n) top = fmaxf(top, sum / channel);
	}
	return top;
}
