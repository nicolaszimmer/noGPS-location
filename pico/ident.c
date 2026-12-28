/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* A record lasts 0.4 ms: five symbols of 1 ms. First records of the MIB, which comes in every frame: they are laid on top of each other as in dsp/stack.c,
 * and tell the channel, the oscillator's true frequency, the cell's width and the number of the frame. With that, records of SIB1: subframe 5 of every
 * eighth frame, which holds the same each time. First its control message, which says where the data are, then those. All that the records say adds up
 * until the checksum is right.
 *
 * Tones are counted from 0 to 1199, as in a cell of 20 MHz; a narrower one has the middle ones. The reference signals (CRS) of all ports lie on
 * every third of them: 400, the grid. */
#include "ident.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "../dsp/grant.h"
#include "../dsp/lte.h"
#include "../dsp/scan.h"
#include "decode.h"

enum { points = 1360,		/* samples of a symbol: 20.4 million a second, tones 15 kHz apart */
       grid = 400, tones = 1200, most_kept = 16, at_once = 5, blind_steps = 111, group_frames = 8,
       most_control = 16, most_records = 112, batches = 2, most_known = 3 };
#define RATE 20.4		/* a microsecond */
#define SYMBOL_US (2192 / 30.72)
#define ALIAS_HZ (1e6 / (4 * SYMBOL_US))	/* what the CRS, four symbols apart, do not tell apart */

/* Where records begin after the subframe's start, us, and which symbols they hold */
static const struct piece { int16_t subframe, at; uint8_t first, count; } pieces[] = {{0, 470, 7, 5}, {5, -19, 0, 5}, {5, 190, 3, 5}, {5, 481, 7, 5}, {5, 690, 10, 4}};

struct kept {
	int32_t frame;
	float delay;
	uint32_t turn;
	int8_t h[3][grid][2];	/* the CRS of symbols 7, 11, and 8 with ports 2 and 3 */
	int8_t y[240][2];	/* the MIB */
};

static struct room {
	union {
		struct { uint32_t raw[ident_values]; int16_t work[2][points][2], y[at_once][tones][2]; };
		struct { int32_t soft[most_kept][4][120]; union { uint8_t word[256][120]; int32_t fits[1024 + 256]; }; uint32_t energy[1024]; };
		int32_t scratch[512][2];
		struct turbo turbo;
	};
	int16_t wave[points][2];		/* cosine and sine, 2^14 */
	int32_t sum[4][grid][2];		/* the ports' channels: of so many records */
	int32_t count[4][2];			/* by the grid's even and odd places */
	int16_t h[4][grid][2];			/* their mean */
	uint8_t crs[9][50];			/* what is sent there */
	uint8_t gold[1920];
	uint8_t bad[tones / 8];			/* tones that the chip itself is on */
	int16_t pilots[4][grid][2];		/* of the record in hand */
	int32_t total[120];
	union {
		struct {		/* for the MIB */
			struct kept kept[most_kept];
			uint8_t rk[240], rl[240], order[120];
			uint32_t power[tones];			/* over all symbols so far */
		};
		struct {		/* for SIB1 */
			struct lte_regs regs;
			int16_t control[3][tones][2];		/* of this record */
			union {
				int16_t controls[3][tones][2];		/* of all records */
				int32_t bits[3 * (LTE_TURBO_MAX + 4)];	/* the message's */
			};
		};
	};
} *R;

static struct ident result;
static struct ident_trace trace;
static struct sib_cell cell;
static struct { int tbs, rv, block, filler, passes, refused; bool has[5]; float typical, clear; } data;	/* refused: records in a row that fitted no way */
/* Where the cell puts the message: it has more than one way, by how much else it has to send. first: the data's first symbol */
enum { most_ways = 4 };
static struct way { int first; struct lte_grant grant; } ways[most_ways];
static int many_ways, control_shift;
static enum { read_mib, read_control, read_data } stage;
static int pci, base, records, up, kept_shift, first_sfn;
static uint32_t first_us;
static int batch;			/* of records for the MIB */
static bool decoded;			/* the MIB has been decoded from several records, which has taken seconds */
static double slow, hz, late;		/* late: the frames against what was expected, us */
static struct { int32_t frame; int piece; } due;
static float cp[2];			/* the cyclic prefixes against their symbols' ends: the frequency, roughly but without doubt */
/* What one message tells for the next one, of whatever cell: what cells here say in their MIB, but for the frame's number; and the oscillator's error, which is the chip's own and
 * so nearly the same each time. Both only make a weak cell's signal easier to find: if they are wrong, no checksum will be right. */
static struct { uint32_t rest; uint8_t ports; } known[most_known];	/* the newest first; ports 0: none */
static bool usual;
static bool by_known, distrust;		/* the MIB was found that way and could not be decoded; and then nothing came of it, so without that now */
static struct { int pci; uint32_t frame_us; double slow, hz; } given;
static float usual_hz;
static uint32_t per_symbol;		/* what the offset left over turns from one symbol to the next, 2^32: a whole turn */

int ident_room(void) { return (int)sizeof(struct room); }
uint32_t *ident_record(void) { return R->raw; }
const struct ident *ident_result(void) { return &result; }
const struct ident_trace *ident_how(void) { return &trace; }

static uint32_t cycles(double c) { return (uint32_t)(int64_t)((c - floor(c)) * 4294967296.0); }
static const int16_t *wave(uint32_t angle) { return R->wave[(angle >> 16) * points >> 16]; }
static int16_t fit16(int32_t v) { return (int16_t)(v > 32767 ? 32767 : v < -32767 ? -32767 : v); }
static int8_t fit8(int32_t v) { return (int8_t)(v > 127 ? 127 : v < -127 ? -127 : v); }
static uint32_t third(uint32_t step) { return (uint32_t)((int32_t)step / 3); }	/* one tone instead of three; it may be negative */
static int from_middle(int k) { return k < tones / 2 ? k - tones / 2 : k - tones / 2 + 1; }
static int tone_of(int g) { return base + 3 * g; }

static bool is_bad(int k) { return R->bad[k / 8] >> (k % 8) & 1; }

static inline void turn(const int16_t *x, uint32_t angle, int32_t out[2])
{
	const int16_t *w = wave(angle);
	out[0] = (x[0] * w[0] - x[1] * w[1]) >> 14, out[1] = (x[0] * w[1] + x[1] * w[0]) >> 14;
}

/* ---- from samples to tones ---- */

/* 1360 = 17 x 5 x 4 x 4 (Stockham). Its result is some 9 times as large as the samples. */
static void transform(int16_t (*x)[2], int16_t (*y)[2])
{
	static const uint8_t radix[4] = {17, 5, 4, 4};
	for (int stage = 0, n = points, s = 1; stage < 4; stage++) {
		const int r = radix[stage], m = n / r;
		for (int p = 0; p < m; p++)
			for (int q = 0; q < s; q++) {
				const int16_t (*a)[2] = (const int16_t (*)[2])x + q + s * p;
				int16_t (*b)[2] = y + q + s * r * p;
				int32_t out[17][2];
				if (r == 4) {
					const int16_t *a0 = a[0], *a1 = a[s * m], *a2 = a[2 * s * m], *a3 = a[3 * s * m];
					const int32_t e0 = a0[0] + a2[0], e1 = a0[1] + a2[1], f0 = a0[0] - a2[0], f1 = a0[1] - a2[1];
					const int32_t g0 = a1[0] + a3[0], g1 = a1[1] + a3[1], h0 = a1[1] - a3[1], h1 = a3[0] - a1[0];
					out[0][0] = (e0 + g0) >> 1, out[0][1] = (e1 + g1) >> 1, out[1][0] = (f0 + h0) >> 1, out[1][1] = (f1 + h1) >> 1;
					out[2][0] = (e0 - g0) >> 1, out[2][1] = (e1 - g1) >> 1, out[3][0] = (f0 - h0) >> 1, out[3][1] = (f1 - h1) >> 1;
				} else {	/* an odd number: pairs from both ends */
					int32_t plus[8][2], minus[8][2], all0 = a[0][0], all1 = a[0][1];
					const int pairs = r / 2, unit = points / r;
					for (int j = 0; j < pairs; j++) {
						const int16_t *c = a[(j + 1) * s * m], *d = a[(r - 1 - j) * s * m];
						plus[j][0] = c[0] + d[0], plus[j][1] = c[1] + d[1], minus[j][0] = c[0] - d[0], minus[j][1] = c[1] - d[1];
						all0 += plus[j][0], all1 += plus[j][1];
					}
					out[0][0] = all0, out[0][1] = all1;
					for (int k = 1; k <= pairs; k++) {
						int32_t p0 = a[0][0] << 14, p1 = a[0][1] << 14, q0 = 0, q1 = 0;
						for (int j = 0, at = 0; j < pairs; j++) {
							if ((at += k) >= r) at -= r;
							const int16_t *w = R->wave[at * unit];
							p0 += plus[j][0] * w[0], p1 += plus[j][1] * w[0], q0 += minus[j][0] * w[1], q1 += minus[j][1] * w[1];
						}
						out[k][0] = (p0 + q1) >> 14, out[k][1] = (p1 - q0) >> 14;
						out[r - k][0] = (p0 - q1) >> 14, out[r - k][1] = (p1 + q0) >> 14;
					}
				}
				b[0][0] = fit16(out[0][0]), b[0][1] = fit16(out[0][1]);
				for (int k = 1; k < r; k++) {
					const int16_t *w = R->wave[p * k * s];
					const int32_t re = out[k][0], im = out[k][1];
					b[k * s][0] = fit16((re * w[0] + im * w[1]) >> 14), b[k * s][1] = fit16((im * w[0] - re * w[1]) >> 14);
				}
			}
		n = m, s *= r;
		int16_t (*const t)[2] = x;
		x = y, y = t;
	}
}

/* The record's symbols, tone by tone, as if each had begun when it was expected. at_us: when the record began, after the subframe. false: they are not all in it */
static bool spectrum(const struct piece *p, double at_us)
{
	int16_t (*const x)[2] = (int16_t (*)[2])R->raw;
	int32_t mean[2] = {0, 0};
	int64_t squares = 0;
	for (int i = 0; i < ident_values; i++) {	/* I in bits 25 to 13, Q below; the chip hears the spectrum mirrored */
		const int32_t v = (int32_t)R->raw[i], re = v << 6 >> 19, im = -(v << 19 >> 19);
		x[i][0] = (int16_t)re, x[i][1] = (int16_t)im;
		mean[0] += re, mean[1] += im, squares += re * re + im * im;
	}
	for (int i = 0; i < 2; i++) mean[i] /= ident_values;
	for (int i = 0; i < ident_values; i++) x[i][0] = (int16_t)(x[i][0] - mean[0]), x[i][1] = (int16_t)(x[i][1] - mean[1]);
	if (!records) {		/* to 128 to 256 on average, for all records alike */
		const float level = sqrtf((float)squares / (2 * ident_values) + 1);
		up = 0;
		for (float v = level; v < 128 && up < 6; v *= 2) up++;
		for (float v = level; v >= 256; v /= 2) up--;
	}
	const int bin = (int)lround(hz / 15000);
	const uint32_t rest = cycles((hz - 15000.0 * bin) / (RATE * 1e6));
	for (int i = 0; i < p->count; i++) {
		const int sym = p->first + i;
		const double from = sym_us(sym / 7, sym % 7) - at_us;
		const int a = (int)ceil((from - 1) * RATE);		/* 1 us early, inside the cyclic prefix */
		if (a < 0 || a + points > ident_values) return false;
		if (a >= 72) {		/* the prefix's last 3.5 us are the same as the symbol's end */
			int32_t c0 = 0, c1 = 0;
			for (int k = a - 72; k < a; k++) {
				const int16_t *u = x[k], *v = x[k + points];
				c0 += (u[0] * v[0] + u[1] * v[1]) >> 6, c1 += (u[0] * v[1] - u[1] * v[0]) >> 6;
			}
			cp[0] += (float)c0, cp[1] += (float)c1;
		}
		uint32_t angle = 0u - rest * (uint32_t)a;
		for (int k = 0; k < points; k++, angle -= rest) {
			const int16_t *w = wave(angle), *v = x[a + k];
			const int32_t re = v[0] * w[0] - v[1] * w[1], im = v[0] * w[1] + v[1] * w[0];
			R->work[0][k][0] = fit16(re >> (14 - up)), R->work[0][k][1] = fit16(im >> (14 - up));
		}
		transform(R->work[0], R->work[1]);
		const uint32_t step = 0u - cycles(0.015 * (a / RATE - from));		/* from tone to tone */
		angle = 0u - cycles((double)((long long)bin * a % points) / points) - (uint32_t)(tones / 2) * step;
		for (int k = 0, at = ((bin - tones / 2) % points + points) % points; k < tones; k++) {
			int32_t v[2];
			turn(R->work[0][at], angle, v);
			if (is_bad(k)) v[0] = v[1] = 0;
			R->y[i][k][0] = fit16(v[0]), R->y[i][k][1] = fit16(v[1]);
			if (stage == read_mib) R->power[k] += (uint32_t)(R->y[i][k][0] * R->y[i][k][0] + R->y[i][k][1] * R->y[i][k][1]) >> 6;
			for (int n = k == tones / 2 - 1 ? 2 : 1; n; n--) if (angle += step, ++at == points) at = 0;		/* nothing is sent on the middle one */
		}
	}
	return true;
}

/* ---- the reference signals ---- */

static int kind_of(int sym) { const int l = sym % 7; return l == 0 ? 0 : l == 1 ? 1 : l == 4 ? 2 : -1; }

/* Is the port on the grid's odd places there? */
static int side(int port, int subframe, int sym) { return (lte_crs_first(pci, port, 2 * subframe + sym / 7, sym % 7) - base) / 3; }

/* A symbol's CRS, each times what was sent, over 2^0.5 */
static void references(const int16_t (*y)[2], int subframe, int sym, int16_t out[grid][2])
{
	const int port = kind_of(sym) == 1 ? 2 : 0;
	const uint8_t *sent = R->crs[subframe ? 3 + 3 * (sym / 7) + kind_of(sym) : kind_of(sym)];
	for (int p = port; p < port + 2; p++) {
		int g = side(p, subframe, sym);
		for (int m = 0; m < grid / 2; m++, g += 2) {
			const int16_t *v = y[tone_of(g)];
			const int two = sent[m / 4] >> (2 * (m % 4)), re = two & 1 ? -v[0] : v[0], im = two & 1 ? -v[1] : v[1], a = two & 2 ? -v[0] : v[0], b = two & 2 ? -v[1] : v[1];
			out[g][0] = (int16_t)((re + b) >> 1), out[g][1] = (int16_t)((im - a) >> 1);
		}
	}
}

static void sent_there(int ns, int l, uint8_t out[50])
{
	uint8_t *g = R->gold;
	lte_gold(1024U * (uint32_t)(7 * (ns + 1) + l + 1) * (uint32_t)(2 * pci + 1) + (uint32_t)(2 * pci + 1), g, 440);
	memset(out, 0, 50);
	for (int m = 0; m < 400; m++) out[m / 8] |= (uint8_t)(g[20 + m] << (m % 8));
}

/* One symbol's CRS as they add up */
struct seen { const int16_t (*h)[2]; const int8_t (*small)[2]; int shift, port, side, after; };	/* side: of the first port; after: symbols after the record's zero */

static inline void value(const struct seen *s, int g, int16_t v[2])
{
	if (s->h) v[0] = s->h[g][0], v[1] = s->h[g][1];
	else v[0] = (int16_t)(s->small[g][0] << s->shift), v[1] = (int16_t)(s->small[g][1] << s->shift);
}

/* How much later than expected, against the channel known so far, and how the record is turned. of: what each symbol says on its own */
static float align(const struct seen *s, int n, float middle, float reach, float *delay, uint32_t *angle, float of[][2])
{
	enum { bins = 100, wide = grid / bins };
	static int32_t q[3][bins][2];		/* static: a Pico has 4 KB for the stack. Whole numbers: it has no others, and this is done hundreds of times for a cell */
	memset(q, 0, sizeof(q));
	const uint32_t step = cycles(0.045 * middle);
	int32_t most = 0;
	for (int i = 0; i < n; i++) {
		uint32_t a = cycles(0.015 * middle * from_middle(base)) - per_symbol * (uint32_t)s[i].after;
		for (int g = 0; g < grid; g++, a += step) {
			if (g == grid / 2) a += third(step);
			const int port = s[i].port + ((g & 1) != s[i].side);
			const int16_t *h = R->h[port][g];
			int16_t v[2];
			int32_t t[2];
			value(&s[i], g, v), turn(v, a, t);
			q[i][g / wide][0] += (t[0] * h[0] + t[1] * h[1] + 32) >> 6, q[i][g / wide][1] += (t[1] * h[0] - t[0] * h[1] + 32) >> 6;		/* rounded: always downwards would add up */
		}
		for (int b = 0; b < bins; b++) for (int j = 0; j < 2; j++) { const int32_t v = q[i][b][j] < 0 ? -q[i][b][j] : q[i][b][j]; if (v > most) most = v; }
	}
	int shift = 0;
	while (most >> shift > 4095) shift++;
	for (int i = 0; i < n; i++) for (int b = 0; b < bins; b++) for (int j = 0; j < 2; j++) q[i][b][j] = (q[i][b][j] + (shift ? 1 << (shift - 1) : 0)) >> shift;
	float best = -1, at = 0;
	int32_t found[2] = {1, 0};
	for (int pass = 0; pass < 2; pass++) {
		const float fine = pass ? 0.01f : 0.06f, half = pass ? 0.06f : reach, from = pass ? at : 0;
		for (float d = -half; d <= half + 1e-4f; d += fine) {
			const double turns = 0.045 * (double)(from + d);
			const uint32_t on = cycles(turns * wide);
			uint32_t a = cycles(turns * (wide / 2 - grid / 2));
			int32_t v[2] = {0};
			for (int b = 0; b < bins; b++, a += on) {
				const int16_t *w = wave(a);
				for (int i = 0; i < n; i++) v[0] += (q[i][b][0] * w[0] - q[i][b][1] * w[1] + 128) >> 8, v[1] += (q[i][b][0] * w[1] + q[i][b][1] * w[0] + 128) >> 8;
			}
			const float p = (float)v[0] * (float)v[0] + (float)v[1] * (float)v[1];
			if (p > best) best = p, *delay = middle + from + d, found[0] = v[0], found[1] = v[1];
		}
		at = *delay - middle;
	}
	*angle = cycles(-(double)atan2f((float)found[1], (float)found[0]) / (2 * M_PI));
	const uint32_t on = cycles(0.045 * (double)at * wide);
	for (int i = 0; i < n && of; i++) {
		int32_t v[2] = {0};
		uint32_t a = cycles(0.045 * (double)at * (wide / 2 - grid / 2));
		for (int b = 0; b < bins; b++, a += on) {
			const int16_t *w = wave(a);
			v[0] += (q[i][b][0] * w[0] - q[i][b][1] * w[1] + 128) >> 8, v[1] += (q[i][b][0] * w[1] + q[i][b][1] * w[0] + 128) >> 8;
		}
		of[i][0] = (float)v[0], of[i][1] = (float)v[1];
	}
	return sqrtf(best) * (float)(1 << shift);
}

static void add_channel(const struct seen *s, float delay, uint32_t angle)
{
	const uint32_t step = cycles(0.045 * delay);
	uint32_t a = cycles(0.015 * delay * from_middle(base)) + angle - per_symbol * (uint32_t)s->after;
	for (int g = 0; g < grid; g++, a += step) {
		if (g == grid / 2) a += third(step);
		int16_t v[2];
		int32_t t[2];
		value(s, g, v), turn(v, a, t);
		int32_t *to = R->sum[s->port + ((g & 1) != s->side)][g];
		to[0] += t[0], to[1] += t[1];
	}
	R->count[s->port][s->side]++, R->count[s->port + 1][!s->side]++;
}

/* The mean; reach: over so many of the port's places of the same kind to both sides */
static void mean_channel(int reach)
{
	for (int p = 0; p < 4; p++)
		for (int g = 0; g < grid; g++) {
			int32_t re = 0, im = 0, n = 0;
			for (int j = g - 2 * reach; j <= g + 2 * reach; j += 2) if (j >= 0 && j < grid) re += R->sum[p][j][0], im += R->sum[p][j][1], n += R->count[p][g & 1];
			R->h[p][g][0] = n ? fit16(re / n) : 0, R->h[p][g][1] = n ? fit16(im / n) : 0;
		}
}

/* A port's channel at any tone, from its places within 9 tones: the nearer the more */
static void channel_at(int port, int k, int32_t out[2])
{
	const bool has[2] = {R->count[port][0] > 0, R->count[port][1] > 0};
	const int outer = (tones - 12 * (cell.nprb ? cell.nprb : 100)) / 2, near = (k - base + 3) / 3 - 1;
	int32_t re = 0, im = 0, n = 0;
	for (int g = near - 3; g <= near + 4; g++) {
		if (g < 0 || g >= grid || !has[g & 1] || tone_of(g) < outer || tone_of(g) >= tones - outer) continue;
		const int d = tone_of(g) - k, w = 10 - (d < 0 ? -d : d);
		if (w > 0) re += w * R->h[port][g][0], im += w * R->h[port][g][1], n += w;
	}
	out[0] = n ? re / n : 0, out[1] = n ? im / n : 0;
}

/* ---- two tones with two QPSK symbols, sent from the ports in turns: 4 soft bits (as in dsp/sib.c) ---- */
static void pair(const int32_t ha[2], const int32_t hb[2], const int32_t r0[2], const int32_t r1[2], int32_t soft[4])
{
	soft[0] = (ha[0] * r0[0] + ha[1] * r0[1] + hb[0] * r1[0] + hb[1] * r1[1]) >> 6;		/* conj(ha) r0 + hb conj(r1) */
	soft[1] = (ha[0] * r0[1] - ha[1] * r0[0] + hb[1] * r1[0] - hb[0] * r1[1]) >> 6;
	soft[2] = (ha[0] * r1[0] + ha[1] * r1[1] - hb[0] * r0[0] - hb[1] * r0[1]) >> 6;		/* conj(ha) r1 - hb conj(r0) */
	soft[3] = (ha[0] * r1[1] - ha[1] * r1[0] - hb[1] * r0[0] + hb[0] * r0[1]) >> 6;
}

/* ---- MIB ---- */

static struct seen kept_symbol(const struct kept *r, int i)
{
	static const int8_t sym[3] = {7, 11, 8};
	return (struct seen){.small = r->h[i], .shift = kept_shift, .port = i == 2 ? 2 : 0, .side = side(i == 2 ? 2 : 0, 0, sym[i]), .after = sym[i] - 7};
}

static void keep(struct kept *r)
{
	static int16_t h[grid][2];
	static const uint8_t sym[3] = {7, 11, 8};
	r->frame = due.frame;
	if (!records) {
		int64_t all = 0;
		for (int k = 0; k < tones; k++) all += R->y[0][k][0] * R->y[0][k][0] + R->y[0][k][1] * R->y[0][k][1];
		kept_shift = 0;
		for (float v = sqrtf((float)all / (2 * tones)); v > 30; v /= 2) kept_shift++;
	}
	for (int i = 0; i < 3; i++) {
		references((const int16_t (*)[2])R->y[sym[i] - 7], 0, sym[i], h);
		for (int g = 0; g < grid; g++) for (int q = 0; q < 2; q++) r->h[i][g][q] = fit8(h[g][q] >> kept_shift);
	}
	for (int m = 0; m < 240; m++) for (int q = 0; q < 2; q++) r->y[m][q] = fit8(R->y[R->rl[m]][tones / 2 - 36 + R->rk[m]][q] >> kept_shift);
}

/* 512 points, in place; what comes out at k turned by k / 512 from one to the next */
static void fourier(int32_t (*x)[2])
{
	enum { n = 512 };
	for (int i = 1, j = 0; i < n; i++) {
		int b = n >> 1;
		for (; j & b; b >>= 1) j ^= b;
		j ^= b;
		if (i < j) for (int q = 0; q < 2; q++) { const int32_t v = x[i][q]; x[i][q] = x[j][q], x[j][q] = v; }
	}
	for (int len = 2; len <= n; len *= 2)
		for (int k = 0; k < len / 2; k++) {
			const int16_t *w = wave((uint32_t)k * (0x80000000u / (uint32_t)(len / 2)));
			const int32_t c = w[0], s = w[1];
			for (int i = k; i < n; i += len) {
				int32_t *a = x[i], *b = x[i + len / 2];
				const int32_t re = (b[0] * c + b[1] * s) >> 14, im = (b[1] * c - b[0] * s) >> 14;
				b[0] = a[0] - re, b[1] = a[1] - im, a[0] += re, a[1] += im;
			}
		}
}

/* How well each delay fits a record without any channel known, as if there were one path: every place of the grid turns by 0.045 of a turn for a us */
static void blind(const struct kept *r, float own[blind_steps])
{
	int32_t (*const x)[2] = R->scratch;
	memset(own, 0, blind_steps * sizeof(own[0]));
	for (int i = 0; i < 2; i++) for (int odd = 0; odd < 2; odd++) {
		memset(x, 0, 512 * sizeof(x[0]));
		for (int g = odd; g < grid; g += 2) x[g][0] = r->h[i][g][0], x[g][1] = r->h[i][g][1];
		fourier(x);
		for (int d = 0; d < blind_steps; d++) {
			const int32_t *v = x[(int)lround(-0.1 * (d - blind_steps / 2) * 0.045 * 512) & 511];
			own[d] += (float)(v[0] * v[0] + v[1] * v[1]);
		}
	}
}

/* The chip has tones of its own. Where one tone is much louder than those around it, nothing is taken from there any more. */
static void leave_out(void)
{
	enum { around = 12, near = 2 };
	for (int k = 0; k < tones; k++) {
		uint32_t sum = 0, n = 0;
		for (int j = k - around; j <= k + around; j++) if (j >= 0 && j < tones && (j < k - near || j > k + near) && !is_bad(j)) sum += R->power[j] >> 5, n++;
		if (n > around && R->power[k] >> 5 > 4 * (sum / n)) R->bad[k / 8] |= (uint8_t)(1 << k % 8);
	}
	for (int i = 0; i < records; i++) {
		struct kept *r = &R->kept[i];
		for (int g = 0; g < grid; g++) if (is_bad(tone_of(g))) for (int j = 0; j < 3; j++) r->h[j][g][0] = r->h[j][g][1] = 0;
		for (int m = 0; m < 240; m++) if (is_bad(tones / 2 - 36 + R->rk[m])) r->y[m][0] = r->y[m][1] = 0;
	}
}

static float first_delay[most_kept];
static int clearest;

/* When each record's symbols begin, without anything known of the channel or the oscillator */
static void find_delays(void)
{
	static float all[blind_steps];
	float own[blind_steps];
	leave_out();
	memset(all, 0, sizeof(all));
	for (int i = 0; i < records; i++) {
		blind(&R->kept[i], own);
		for (int d = 0; d < blind_steps; d++) all[d] += own[d];
	}
	/* The search for cells has told the time, so what is far from it has to be that much clearer */
	float mean = 1e-9f;
	for (int d = 0; d < blind_steps; d++) mean += all[d] / blind_steps;
	for (int d = 0; d < blind_steps; d++) { const float us = 0.1f * (float)(d - blind_steps / 2); all[d] = all[d] / mean - 0.12f / sqrtf((float)records) * us * us; }
	int top = 0;
	for (int d = 1; d < blind_steps; d++) if (all[d] > all[top]) top = d;
	/* Each record's own delay is not far from that. The clearest of them comes first, below */
	float clear = -1;
	for (int i = 0; i < records; i++) {
		blind(&R->kept[i], own);
		int at = top;
		for (int d = 0; d < blind_steps; d++) if (abs(d - top) <= 20 && own[d] > own[at]) at = d;
		first_delay[i] = 0.1f * (float)(at - blind_steps / 2);
		if (own[at] > clear) clear = own[at], clearest = i;
	}
}

/* All kept records on top of each other: their delays and turns, the frequency, the channel. other: how many of the frequencies that the CRS do
 * not tell apart are likelier than the one to try, 0 to 2 */
static void settle(int other)
{
	if (!other) find_delays();
	for (int i = 0; i < records; i++) R->kept[i].delay = first_delay[i];

	/* The frequency: a port's places in symbol 11 are between its places in symbol 7 */
	float c0 = 0, c1 = 0;
	for (int i = 0; i < records; i++) {
		const struct kept *r = &R->kept[i];
		const uint32_t step = cycles(0.045 * (double)r->delay);
		const int16_t *w = wave(step);
		for (int g = 1; g + 1 < grid; g++) {
			if (g == grid / 2 || g == grid / 2 - 1) continue;
			const int8_t *a = r->h[0][g - 1], *b = r->h[0][g + 1], *x = r->h[1][g];
			/* the one before is turned less by the delay, the other more */
			const int32_t re = (a[0] + b[0]) * w[0] + (a[1] - b[1]) * w[1], im = (a[1] + b[1]) * w[0] + (b[0] - a[0]) * w[1];
			c0 += (float)((x[0] * (re >> 7) + x[1] * (im >> 7)) >> 3), c1 += (float)((x[1] * (re >> 7) - x[0] * (im >> 7)) >> 3);
		}
	}
	const double near = atan2(c1, c0) / (2 * M_PI) * ALIAS_HZ, rough = atan2(cp[1], cp[0]) / (2 * M_PI) - hz / 15000;
	/* The oscillator is off by less than 5 kHz: three are left. The prefixes tell which first, unless the chip's own tones have misled them. */
	double off = near;
	int before[3] = {0};
	float far[3];
	for (int k = 0; k < 3; k++) { const double d = rough - (near + (k - 1) * ALIAS_HZ) / 15000; far[k] = (float)fabs(d - round(d)); }
	for (int k = 0; k < 3; k++) for (int j = 0; j < 3; j++) before[k] += far[j] < far[k] || (far[j] == far[k] && j < k);
	for (int k = 0; k < 3; k++) if (before[k] == other) off = near + (k - 1) * ALIAS_HZ;
	/* The usual error is a better hint for a weak cell. But the crystal is part of it, and that is known to a millionth only: 2.6 kHz. So first what is nearest to it, then
	 * it itself, and then the other two all the same. */
	if (usual && records > 2) {
		int nearer[3] = {0};
		for (int k = 0; k < 3; k++) far[k] = fabsf((float)(near + (k - 1) * ALIAS_HZ) - usual_hz);
		for (int k = 0; k < 3; k++) for (int j = 0; j < 3; j++) nearer[k] += far[j] < far[k] || (far[j] == far[k] && j < k);
		off = usual_hz;
		for (int k = 0; k < 3; k++) if (nearer[k] == (other ? other - 1 : 0) && other != 1) off = near + (k - 1) * ALIAS_HZ;
	}
	trace.offset_hz = (float)off, per_symbol = cycles(off * SYMBOL_US * 1e-6);

	/* The channel: first of a single record, the clearest, smoothed; then of all */
	for (int again = 0; again < 4; again++) {
		if (again) for (int i = 0; i < records; i++) {
			struct kept *r = &R->kept[i];
			const struct seen s[2] = {kept_symbol(r, 0), kept_symbol(r, 1)};
			align(s, 2, r->delay, 0.6f, &r->delay, &r->turn, NULL);
		}
		memset(R->sum, 0, sizeof(R->sum)), memset(R->count, 0, sizeof(R->count));
		for (int i = 0; i < records; i++) {
			if (!again && i != clearest) continue;
			if (!again) R->kept[i].turn = 0;
			for (int j = 0; j < 3; j++) {
				const struct seen s = kept_symbol(&R->kept[i], j);
				add_channel(&s, R->kept[i].delay, R->kept[i].turn);
			}
		}
		mean_channel(again < 3 && records < 8 ? 3 : again < 3 ? 1 : 0);
	}
}

/* The computing takes seconds, and until the next record a crystal that is a little different from what was thought moves the frames by microseconds. The
 * records' delays tell: they lie on a line. */
static void follow_clock(void)
{
	double n = records, x = 0, y = 0, xx = 0, xy = 0, off = 0;
	for (int i = 0; i < records; i++) {
		const double f = R->kept[i].frame, d = R->kept[i].delay;
		x += f / n, y += d / n;
	}
	for (int i = 0; i < records; i++) { const double f = R->kept[i].frame - x; xx += f * f, xy += f * (R->kept[i].delay - y); }
	/* us a frame. A record begins within the microsecond that the chip names, so few records close together say less than what was known before: that is right to
	 * 0.3 millionths. */
	double slope = records > 3 ? xy / (xx + 0.3 * 0.3 / (0.003 * 0.003)) : 0;
	for (int i = 0; i < records; i++) { const double d = R->kept[i].delay - y - slope * (R->kept[i].frame - x); off += d * d / n; }
	if (records > 1 && off > 0.5 * 0.5) return;		/* no line: not even the delays are known */
	if (fabs(slope) > 0.02) slope = 0;			/* 2 millionths */
	const double zero = y - slope * x;
	for (int i = 0; i < records; i++) R->kept[i].delay -= (float)(zero + slope * R->kept[i].frame);
	slow += slope * 1e-4, late += zero;
}

/* The MIB counts the frames, so it differs from one 40 ms to the next. How dsp/stack.c deals with that: for each number that the first frame may have,
 * its part of the code word is taken away, and all records add up to the same rest. from, n: these records; a single one tells its number itself. */
/* The soft bits of n records' MIBs, as if sent from so many ports: into R->soft, by record and by which quarter of the 40 ms it is. Returns their power. */
static int32_t middle[4][72][2];	/* the ports' channels there */
static double mib_bits(int from, int n, int t)
{
	const int32_t (*const h)[72][2] = (const int32_t (*)[72][2])middle;
	int64_t power = 1;
	memset(R->soft, 0, sizeof(R->soft));
	for (int i = 0; i < n; i++) {
		const struct kept *r = &R->kept[from + i];
		const uint32_t later = cycles(0.015 * (double)r->delay);
		for (int m = 0; m < 240; m += 2) {
			int32_t v[2][2], b[4], ha[2], hb[2] = {0, 0};
			for (int j = 0; j < 2; j++) {
				const int k = R->rk[m + j];
				const int16_t y[2] = {(int16_t)(r->y[m + j][0] << kept_shift), (int16_t)(r->y[m + j][1] << kept_shift)};
				turn(y, later * (uint32_t)from_middle(tones / 2 - 36 + k) + r->turn - per_symbol * R->rl[m + j], v[j]);
			}
			const int k0 = R->rk[m], k1 = R->rk[m + 1], a = t == 2 ? m / 2 % 2 : 0, q = t == 2 ? a + 2 : 1;
			if (t) {
				for (int j = 0; j < 2; j++) ha[j] = (h[a][k0][j] + h[a][k1][j]) / 2, hb[j] = (h[q][k0][j] + h[q][k1][j]) / 2;
				pair(ha, hb, v[0], v[1], b);
			} else {
				int32_t c[4];
				pair(h[0][k0], hb, v[0], v[1], c), b[0] = c[0], b[1] = c[1];
				pair(h[0][k1], hb, v[0], v[1], c), b[2] = c[2], b[3] = c[3];
			}
			for (int j = 0; j < 4; j++) {
				power += (int64_t)b[j] * b[j];
				for (int part = 0; part < 4; part++) R->soft[i][part][R->order[(2 * m + j) % 120]] += R->gold[480 * part + 2 * m + j] ? -b[j] : b[j];
			}
		}
	}
	return (double)power;
}

static void mib_word(unsigned message, int t, uint8_t word[120])
{
	uint8_t bits[40], *d[3] = {word, word + 40, word + 80};
	for (int i = 0; i < 24; i++) bits[i] = (uint8_t)(message >> (23 - i) & 1);
	const unsigned crc = lte_crc(bits, 24, 0x1021, 16) ^ (t == 0 ? 0 : t == 1 ? 0xffffu : 0x5555u);
	for (int i = 0; i < 16; i++) bits[24 + i] = (uint8_t)(crc >> (15 - i) & 1);
	lte_conv_encode(bits, 40, d);
}

static const uint8_t mib_ports[3] = {1, 2, 4};

/* The sum of n records' MIBs without the frame's number, if that was first in the first of them; and what it decodes to, false: nothing. R->word: of the numbers alone. If n
 * is more than 1 the number in it has to be 0, or it was another one. */
static bool decode_sum(int from, int n, int first, int numbers, int32_t total[120], unsigned *rest)
{
	static int16_t soft[120];
	uint8_t bits[40];
	memset(total, 0, 120 * sizeof(total[0]));
	for (int i = 0; i < n; i++) {
		const int sfn = first + (n > 1 ? R->kept[from + i].frame - R->kept[from].frame : 0), part = sfn & 3;
		const uint8_t *w = R->word[(sfn >> 2 & 255) % numbers];
		const int32_t *s = R->soft[i][part];
		for (int j = 0; j < 120; j++) total[j] += w[j] ? -s[j] : s[j];
	}
	int32_t most = 1;
	for (int j = 0; j < 120; j++) { const int32_t a = total[j] < 0 ? -total[j] : total[j]; if (a > most) most = a; }
	for (int j = 0; j < 120; j++) soft[j] = (int16_t)((int64_t)total[j] * 8000 / most);
	conv_decode(soft, 40, bits);
	unsigned crc = 0;
	*rest = 0;
	for (int k = 0; k < 24; k++) *rest = *rest << 1 | bits[k];
	for (int k = 24; k < 40; k++) crc = crc << 1 | bits[k];
	return crc == lte_crc(bits, 24, 0x1021, 16) && *rest >> 21 <= 5;
}

/* By how many bits the soft bits have to be smaller, so that n records' together stay below this */
static int smaller(int n, int32_t below)
{
	int32_t most = 0;
	for (int i = 0; i < n; i++) for (int part = 0; part < 4; part++) for (int j = 0; j < 120; j++) {
		const int32_t v = R->soft[i][part][j] < 0 ? -R->soft[i][part][j] : R->soft[i][part][j];
		if (v > most) most = v;
	}
	int shift = 0;
	while ((int64_t)n * most >> shift >= below) shift++;
	return shift;
}

/* How well the soft bits of n records fit this content with each of the 1024 numbers of the frame, if that was the first one's: R->fits. The code is linear: a bit of the
 * number turns always the same bits of the word around. So the soft bits go into 256 places, by which bits of the number turn them, and a Hadamard transform makes the
 * fits of all 256 numbers / 4 of them at once: 2000 additions instead of 30000. */
static void fit_numbers(int from, int n, unsigned rest, int t, int shift)
{
	uint8_t word[120], other[120], turned[120] = {0};
	mib_word(rest, t, word);
	for (int b = 0; b < 8; b++) {
		mib_word(rest | 1u << (10 + b), t, other);
		for (int j = 0; j < 120; j++) turned[j] |= (uint8_t)((other[j] ^ word[j]) << b);
	}
	int32_t *const fits = R->fits, *const x = R->fits + 1024;
	memset(fits, 0, 1024 * sizeof(fits[0]));
	for (int i = 0; i < n; i++) {
		const int later = R->kept[from + i].frame - R->kept[from].frame;
		for (int part = 0; part < 4; part++) {
			const int32_t *s = R->soft[i][part];
			memset(x, 0, 256 * sizeof(x[0]));
			for (int j = 0; j < 120; j++) x[turned[j]] += word[j] ? -(s[j] >> shift) : s[j] >> shift;
			for (int half = 1; half < 256; half *= 2) for (int a = 0; a < 256; a += 2 * half) for (int k = a; k < a + half; k++) {
				const int32_t p = x[k], q = x[k + half];
				x[k] = p + q, x[k + half] = p - q;
			}
			for (int v = 0; v < 256; v++) fits[(4 * v + part - later) & 1023] += x[v];
		}
	}
}

/* One of the MIBs known already, with any number of the frame? That needs some 5 dB less than to decode one. */
static bool find_known(int from, int n, unsigned *message)
{
	float best = 0, second = 0;
	int with = 0;
	for (int t = 0; t < 3; t++) {
		double power = 0;
		int shift = 0;
		for (int k = 0; k < most_known; k++) {
			if (known[k].ports != mib_ports[t]) continue;
			const unsigned rest = known[k].rest;
			if (power <= 0) power = mib_bits(from, n, t), shift = smaller(n, 1 << 24);		/* 120 of them */
			fit_numbers(from, n, rest, t, shift);
			int32_t top = 0, next = 0;
			int first = 0;
			for (int f = 0; f < 1024; f++) if (R->fits[f] > top) next = top, top = R->fits[f], first = f; else if (R->fits[f] > next) next = R->fits[f];
			const float scale = (float)((double)(1 << shift) / sqrt(power)), score = (float)top * scale, after = (float)next * scale;
			if (score > best) second = best > after ? best : after, best = score, cell.ports = mib_ports[t], *message = rest, first_sfn = first - R->kept[from].frame, with = t;
			else if (score > second) second = score;
		}
	}
	trace.mib_score = best, by_known = true;
	if (best < 6 || best < 1.25f * second) return false;		/* chance reaches 4 to 5 among so many */
	/* Another cell's MIB may fit a little although this one says something else. If the sum can be decoded, that is what it says. */
	unsigned rest;
	mib_bits(from, n, with);
	for (unsigned v = 0; v < 256; v++) mib_word(v << 10, with, R->word[v]);
	if (n > 1 && decode_sum(from, n, first_sfn + R->kept[from].frame, 256, R->total, &rest) && !(rest >> 10 & 255)) *message = rest, by_known = false;
	return true;
}

/* How well a decoded message fits the sum it comes from */
static float fits_sum(unsigned rest, const int32_t total[120], double power)
{
	uint8_t bits[40], word[120], *d[3] = {word, word + 40, word + 80};
	for (int k = 0; k < 24; k++) bits[k] = rest >> (23 - k) & 1;
	const unsigned crc = lte_crc(bits, 24, 0x1021, 16);
	for (int k = 0; k < 16; k++) bits[24 + k] = (uint8_t)(crc >> (15 - k) & 1);
	lte_conv_encode(bits, 40, d);
	double fit = 0;
	for (int j = 0; j < 120; j++) fit += word[j] ? -total[j] : total[j];
	return (float)(fit / sqrt(power));
}

/* Any MIB, by decoding the sum of several records. To decode it for each of 1024 numbers and 3 numbers of antennas takes 6 s. But with the right number the records add up,
 * and with others less. And numbers that differ in the same bits for all records give the same sum but for these bits, so one of them will do: what it decodes to
 * says which it should have been. */
static bool find_any(int from, int n, unsigned *message)
{
	enum { tries = 24 };
	float best = 0, second = 0;
	for (int t = 0; t < 3; t++) {
		int found = -1;
		const double power = mib_bits(from, n, t);
		int32_t *const total = R->total;
		const int shift = smaller(n, 4096);		/* 120 squares */
		for (unsigned v = 0; v < 256; v++) mib_word(v << 10, t, R->word[v]);
		for (int first = 0; first < 1024; first++) {
			int32_t sum[120] = {0};
			uint32_t all = 0;
			for (int i = 0; i < n; i++) {
				const int sfn = first + R->kept[from + i].frame - R->kept[from].frame;
				const uint8_t *w = R->word[sfn >> 2 & 255];
				const int32_t *s = R->soft[i][sfn & 3];
				for (int j = 0; j < 120; j++) { const int32_t v = s[j] >> shift; sum[j] += w[j] ? -v : v; }
			}
			for (int j = 0; j < 120; j++) all += (uint32_t)(sum[j] * sum[j]);
			R->energy[first] = all;
		}
		for (int k = 0; k < tries; k++) {
			int first = 0;
			for (int f = 1; f < 1024; f++) if (R->energy[f] > R->energy[first]) first = f;
			const uint32_t top = R->energy[first];
			if (!top) break;
			for (int f = 0; f < 1024; f++) if (R->energy[f] == top) R->energy[f] = 0;
			unsigned rest;
			if (!decode_sum(from, n, first, 256, total, &rest)) continue;
			if (rest >> 10 & 255) {
				first ^= (int)(rest >> 10 & 255) << 2;
				if (!decode_sum(from, n, first, 256, total, &rest) || rest >> 10 & 255) continue;
			}
			if (first == found) continue;		/* the same again */
			const float score = fits_sum(rest, total, power);
			if (score > best) second = best, best = score, found = first, cell.ports = mib_ports[t], *message = rest, first_sfn = first - R->kept[from].frame;
			else if (score > second) second = score;
		}
	}
	trace.mib_score = best;
	return best > 7 && best > 1.3f * second;
}

/* A single record's, by decoding it: 12 guesses */
static bool find_mib(int from, unsigned *message)
{
	int32_t *const total = R->total;
	float best = 0, second = 0;
	for (int t = 0; t < 3; t++) {
		const double power = mib_bits(from, 1, t);
		mib_word(0, t, R->word[0]);
		for (int first = 0; first < 4; first++) {
			unsigned rest;
			if (!decode_sum(from, 1, first, 1, total, &rest)) continue;
			const float score = fits_sum(rest, total, power);
			if (score > best) {
				second = best, best = score, cell.ports = mib_ports[t], *message = rest;
				first_sfn = (int)(rest >> 10 & 255) * 4 + first - R->kept[from].frame;
			} else if (score > second) second = score;
		}
	}
	trace.mib_score = best;
	/* Chance passes the checksum once in 5000 times, and then fits with 7 or so */
	return best > 9.5f && best > 1.3f * second;
}

/* ---- SIB1 ---- */

static void go_to_control(void)
{
	stage = read_control, due.piece = 1;
	many_ways = 0;
	memset(R->controls, 0, sizeof(R->controls));
	lte_regs(&cell, 1, &R->regs);
}

static void after_mib(unsigned m)
{
	const uint32_t rest = m & ~(255u << 10);
	int at = 0;
	while (at < most_known - 1 && known[at].ports && (known[at].rest != rest || known[at].ports != cell.ports)) at++;
	for (; at; at--) known[at] = known[at - 1];
	known[0].rest = rest, known[0].ports = (uint8_t)cell.ports;
	static const uint8_t width[6] = {6, 15, 25, 50, 75, 100};
	cell.pci = pci, cell.nprb = width[m >> 21], cell.phich_ext = m >> 20 & 1, cell.phich_res = m >> 18 & 3;
	hz += trace.offset_hz, per_symbol = 0;
	usual = true, usual_hz = trace.offset_hz;
	trace.sfn = first_sfn & 1023;
	/* from here on the kept records' room holds something else */
	go_to_control();
}

static struct { float delay; uint32_t angle, step; } now;		/* this record's */

/* Two tones of a symbol of the record: 4 soft bits */
static void both(int i, int k0, int k1, int group, int32_t soft[4])
{
	int32_t v[2][2], ha[2][2], hb[2][2] = {{0}};
	const int k[2] = {k0, k1}, a = cell.ports == 4 ? group & 1 : 0, b = a + (cell.ports == 4 ? 2 : 1);
	for (int j = 0; j < 2; j++) {
		turn(R->y[i][k[j]], now.angle + now.step * (uint32_t)from_middle(k[j]), v[j]);
		channel_at(a, k[j], ha[j]);
		if (cell.ports > 1) channel_at(b, k[j], hb[j]);
	}
	if (cell.ports == 1) {
		int32_t c[4];
		pair(ha[0], hb[0], v[0], v[1], c), soft[0] = c[0], soft[1] = c[1];
		pair(ha[1], hb[0], v[0], v[1], c), soft[2] = c[2], soft[3] = c[3];
		return;
	}
	for (int q = 0; q < 2; q++) ha[0][q] = (ha[0][q] + ha[1][q]) / 2, hb[0][q] = (hb[0][q] + hb[1][q]) / 2;
	pair(ha[0], hb[0], v[0], v[1], soft);
}

/* The four tones of a REG that starts at tone k of the cell */
static void reg_tones(int l, int k, int t[4])
{
	const bool wide = l == 0 || (l == 1 && cell.ports == 4);
	for (int i = 0, n = 0; n < 4; i++) if (!wide || (k + i) % 3 != pci % 3) t[n++] = k + i;
}

/* The control region of this record */
static void take_control(void)
{
	const int nsc = 12 * cell.nprb, outer = (tones - nsc) / 2;
	if (!trace.control_records) {		/* so that they fill 9 of the 16 bits: a sum of 16 still fits */
		float all = 0;
		int n = 0;
		for (int k = 0; k + 1 < nsc; k += 30, n++) {
			int32_t s[4];
			both(0, outer + k + (pci % 3 == k % 3), outer + k + 1 + (pci % 3 == k % 3 || pci % 3 == (k + 1) % 3), 0, s);
			for (int j = 0; j < 4; j++) all += fabsf((float)s[j]) / 4;
		}
		control_shift = 0;
		for (float v = all / (float)n; v > 500; v /= 2) control_shift++;
	}
	for (int l = 0; l < 3; l++)
		for (int k = 0; k < nsc; k += l == 0 || (l == 1 && cell.ports == 4) ? 6 : 4) {
			int t[4];
			int32_t s[4];
			reg_tones(l, k, t);
			for (int j = 0; j < 4; j += 2) {
				both(l, outer + t[j], outer + t[j + 1], j / 2, s);
				for (int q = 0; q < 4; q++) R->control[l][t[j + q / 2]][q % 2] = fit16(s[q] >> control_shift);
			}
		}
}

static int16_t (*region)[tones][2];		/* the control region in use: this record's or the sum of all */
static void reg_bits(int reg, int32_t soft[8])
{
	const int nsc = 12 * cell.nprb, l = reg / nsc;
	int t[4];
	reg_tones(l, reg % nsc, t);
	for (int j = 0; j < 4; j++) soft[2 * j] = region[l][t[j]][0], soft[2 * j + 1] = region[l][t[j]][1];
}

/* The size of the control region, most likely first */
static float control_size(int order[3])
{
	int32_t soft[32];
	float sum = 1, score[3] = {0};
	lte_gold((uint32_t)(5 + 1) * (uint32_t)(2 * pci + 1) * 512U + (uint32_t)pci, R->gold, 32);
	for (int i = 0; i < 4; i++) reg_bits(R->regs.pcfich[i], soft + 8 * i);
	for (int i = 0; i < 32; i++) {
		const float v = (float)(R->gold[i] ? -soft[i] : soft[i]);
		sum += fabsf(v);
		for (int c = 0; c < 3; c++) score[c] += i % 3 == c ? v : -v;	/* 011.., 101.., 110.. */
	}
	for (int i = 0; i < 3; i++) order[i] = i;
	for (int i = 0; i < 2; i++)
		for (int j = 0; j < 2; j++)
			if (score[order[j]] < score[order[j + 1]]) { const int t = order[j]; order[j] = order[j + 1], order[j + 1] = t; }
	return score[order[0]] / sum;
}

/* A control message of n bits to all phones, on level CCEs from cce on. The scrambling is in gold. */
static bool control_message(int cfi, int cce, int level, int n, uint8_t *bits)
{
	static int32_t sum[3 * LTE_CONV_MAX];
	static int16_t soft[3 * LTE_CONV_MAX];
	const int len = n + 16;
	uint8_t st[3 * LTE_CONV_MAX], ix[3 * LTE_CONV_MAX], got[LTE_CONV_MAX];
	const int order = lte_conv_order(len, st, ix);
	memset(sum, 0, sizeof(sum));
	for (int i = 0; i < 9 * level; i++) {
		int32_t s[8];
		reg_bits(R->regs.pdcch[cfi - 1][9 * cce + i], s);
		for (int j = 0; j < 8; j++) {
			const int e = (8 * i + j) % order;
			sum[len * st[e] + ix[e]] += R->gold[72 * cce + 8 * i + j] ? -s[j] : s[j];
		}
	}
	int32_t most = 1;
	for (int j = 0; j < 3 * len; j++) { const int32_t a = sum[j] < 0 ? -sum[j] : sum[j]; if (a > most) most = a; }
	for (int j = 0; j < 3 * len; j++) soft[j] = (int16_t)((int64_t)sum[j] * 8000 / most);
	conv_decode(soft, len, got);
	const uint32_t crc = lte_crc(got, n, 0x1021, 16) ^ 0xffff;		/* SI-RNTI */
	for (int i = 0; i < 16; i++) if (got[n + i] != (crc >> (15 - i) & 1U)) return false;
	memcpy(bits, got, (size_t)n);
	return true;
}

static bool find_grant(struct way *out)
{
	int order[3];
	const int na = lte_size_1a(&cell), nc = lte_size_1c(&cell);
	trace.control = control_size(order);
	lte_gold(5U * 512U + (uint32_t)pci, R->gold, 72 * 16);
	for (int i = 0; i < 3; i++) {
		const int control = order[i] + 1 + (cell.nprb <= 10);
		if (control > 3) continue;		/* a fourth symbol only with 1.4 MHz; not supported */
		for (int level = 8; level >= 4; level /= 2)
			for (int cce = 0; cce < 16 && cce + level <= R->regs.cce[control - 1]; cce += level) {
				uint8_t bits[LTE_CONV_MAX];
				bool found = control_message(control, cce, level, na, bits) && lte_read_1a(&cell, bits, &out->grant);
				if (!found) found = control_message(control, cce, level, nc, bits) && lte_read_1c(&cell, bits, &out->grant);
				if (!found || lte_turbo_size(out->grant.tbs + 24) < 0) continue;
				out->first = control;
				return true;
			}
	}
	return false;
}

/* Another way that the cell sends this message. -1: another message, or no room */
static int learn_way(const struct way *w)
{
	static const uint8_t version[4] = {0, 2, 3, 1};		/* of the frames 0, 2, 4, 6: only format 1C does not say it */
	const int rv = w->grant.rv < 0 ? version[(first_sfn + due.frame) >> 1 & 3] : w->grant.rv;
	if (!many_ways) {
		stage = read_data;
		data.tbs = w->grant.tbs, data.rv = rv, data.block = lte_turbo_size(data.tbs + 24), data.filler = data.block - data.tbs - 24, data.passes = data.refused = 0, data.typical = 0;
		memset(data.has, 0, sizeof(data.has)), memset(R->bits, 0, sizeof(R->bits));
	} else if (w->grant.tbs != data.tbs || rv != data.rv) return -1;
	for (int i = 0; i < many_ways; i++) if (ways[i].first == w->first && !memcmp(ways[i].grant.prb, w->grant.prb, sizeof(w->grant.prb))) return i;
	if (many_ways == most_ways) return -1;
	trace.dci++;
	return ways[many_ways] = *w, many_ways++;
}

/* The data's soft bits in this record, if they came that way. add: each to its place in the code. Else only how well they agree with what is there already,
 * -1 to 1; of how many bits that can be said: common. */
static float take_data(const struct piece *piece, const struct way *way, bool add, int *common)
{
	const int nsc = 12 * cell.nprb, outer = (tones - nsc) / 2, mid = nsc / 2 - 36;
	uint32_t x1 = 1, x2 = 0xffffU << 14 | 5U << 9 | (uint32_t)pci;	/* the scrambling, bit by bit */
#define NEXT (x1 = x1 >> 1 | ((x1 >> 3 ^ x1) & 1U) << 30, x2 = x2 >> 1 | ((x2 >> 3 ^ x2 >> 2 ^ x2 >> 1 ^ x2) & 1U) << 30)
	for (int i = 0; i < 1600; i++) NEXT;
	int n = 0, length;
	int at = lte_turbo_begin(data.block, data.rv, &length);
	float both_ways = 0, here_only = 0, there_only = 0;
	*common = 0;
	for (int l = way->first; l < 14; l++) {
		const int i = l - piece->first;
		const bool here = i >= 0 && i < piece->count, sync = l == 5 || l == 6;
		bool crs[6] = {false};
		for (int p = 0; p < cell.ports; p++) { const int v = lte_crs_first(pci, p, 10 + l / 7, l % 7); if (v >= 0) crs[v] = true; }
		if (l >= piece->first + piece->count) break;
		int k0 = -1;
		for (int k = 0; k < nsc; k++) {
			if (!way->grant.prb[l / 7][k / 12]) { k += 11 - k % 12; continue; }
			if (crs[k % 6] || (sync && k >= mid && k < mid + 72)) continue;
			if (k0 < 0) { k0 = k; continue; }
			int32_t s[4];
			if (here) both(i, outer + k0, outer + k, n / 4, s);
			for (int j = 0; j < 4; j++) {
				int to;
				while ((to = lte_turbo_at(data.block, data.filler, at)) < 0) if (++at == length) at = 0;	/* nothing is sent of these */
				if (++at == length) at = 0;
				if (here) {
					const int32_t v = (x1 ^ x2) & 1 ? -s[j] : s[j], b = R->bits[to];
					if (add) R->bits[to] += v;
					else if (b) {
						const float f = (float)v, g = (float)b;
						both_ways += f * g, here_only += f * f, there_only += g * g, ++*common;
					}
				}
				NEXT;
			}
			n += 4, k0 = -1;
		}
	}
#undef NEXT
	return both_ways / sqrtf(here_only * there_only + 1);
}

/* A record whose control region is not known: the way that fits best. false: it fits none, so it came in a way not seen yet, or what is there is wrong. */
static bool add_data(const struct piece *p, int known)
{
	int best = known, common = 0;
	float top = -2;
	for (int i = 0; i < many_ways && known < 0; i++) {
		int n;
		const float fit = take_data(p, &ways[i], false, &n);
		if (fit > top) top = fit, best = i, common = n;
	}
	if (known < 0 && common > 40) {
		if (top < 0.35f * data.typical || top < 0.05f) return false;
		if (top > data.typical) data.typical = top;
	}
	int n;
	take_data(p, &ways[best], true, &n);
	return true;
}

static void start_again(void) { memset(R->bits, 0, sizeof(R->bits)), data.typical = 0, data.refused = 0; }

static bool read_message(void)
{
	static struct sib1_info info;
	static uint8_t msg[LTE_TURBO_MAX / 8];
	if (!turbo_decode(&R->turbo, R->bits, data.block, data.filler)) return false;
	memset(msg, 0, sizeof(msg));
	for (int i = 0; i < data.tbs; i++) msg[i / 8] |= (uint8_t)(R->turbo.c[data.filler + i] << (7 - i % 8));
	if (sib1_cell(msg, data.tbs / 8, &info)) return false;
	result = (struct ident){.mcc = info.plmn[0].mcc, .mnc = info.plmn[0].mnc, .mnc_digits = info.plmn[0].mnc_digits, .networks = info.nplmn, .tac = info.tac,
				.cell_id = info.cell_id, .band = info.band, .prb = cell.nprb, .ports = cell.ports, .barred = info.barred};
	return true;
}

/* A record of SIB1 against the channel: when it came and how it is turned; and what it tells about the channel. false: the cell is hardly in it, so it tells nothing */
static bool place_record(const struct piece *p)
{
	int16_t (*const h)[grid][2] = R->pilots;
	struct seen s[4];
	int n = 0, timed = 0;
	float of[3][2];
	/* first the two ports that every symbol with four has */
	for (int two = 0; two < 2; two++)
		for (int sym = p->first; sym < p->first + p->count; sym++) {
			const int kind = kind_of(sym);
			if (kind < 0 || (kind == 1) != two || (two && cell.ports < 4) || n == 4) continue;
			references((const int16_t (*)[2])R->y[sym - p->first], 5, sym, h[n]);
			s[n] = (struct seen){.h = (const int16_t (*)[2])h[n], .port = 2 * two, .side = side(2 * two, 5, sym), .after = sym - p->first};
			n++, timed += !two;
		}
	float middle = 0;
	if (!trace.control_records) {		/* the first, perhaps after seconds of computing; piece by piece, as align sees less of what is far from the middle */
		const float far = decoded ? 5 : 1;
		float best = -1;
		for (float m = -far; m <= far; m += 1) {
			float d;
			uint32_t a;
			const float p = align(s, timed, m, 0.54f, &d, &a, NULL);
			if (p > best) best = p, middle = d;
		}
	}
	/* The weaker the cell, the less a single record says about its time and frequency */
	const float each = trace.mib_score / sqrtf((float)trace.mib_records), q = each < 8 ? each / 8 : 1;
	const float fit = align(s, timed, middle, 0.4f + 1.1f * q, &now.delay, &now.angle, of);
	float here = 1, usually = 1;
	for (int i = 0; i < timed; i++) for (int g = 0; g < grid; g++) {
		const int16_t *a = s[i].h[g], *b = R->h[s[i].port + ((g & 1) != s[i].side)][g];
		here += (float)a[0] * a[0] + (float)a[1] * a[1], usually += (float)b[0] * b[0] + (float)b[1] * b[1];
	}
	const float clear = fit / sqrtf(here * usually);
	if (p == &pieces[1]) data.clear += (clear - data.clear) / (float)(trace.control_records < 8 ? trace.control_records + 1 : 8);		/* it is always sent */
	else if (clear < 0.35f * data.clear) return false;
	if (timed > 1) {	/* the crystal gets warmer: the frequency from the first of them to the last */
		const float *a = of[0], *b = of[timed - 1];
		const double turned = atan2f(b[1] * a[0] - b[0] * a[1], b[0] * a[0] + b[1] * a[1]) / (2 * M_PI);
		hz += 0.3 * q * q * turned / ((s[timed - 1].after - s[0].after) * SYMBOL_US * 1e-6);
	}
	for (int i = 0; i < n; i++) add_channel(&s[i], now.delay, now.angle);
	for (int q = 0; q < 4; q++)		/* what is long ago counts less */
		for (int o = 0; o < 2; o++)
			if (R->count[q][o] > 40) {
				R->count[q][o] /= 2;
				for (int g = o; g < grid; g += 2) R->sum[q][g][0] /= 2, R->sum[q][g][1] /= 2;
			}
	mean_channel(0);
	late += trace.control_records ? 0.5 * q * now.delay : now.delay;
	now.step = cycles(0.015 * (double)now.delay);
	return true;
}

/* ---- all of it ---- */

void ident_begin(void *room, int number, uint32_t frame_us, double crystal, double offset)
{
	uint8_t st[120], ix[120];
	R = room;
	pci = number, base = pci % 3, first_us = frame_us, slow = crystal, hz = offset, late = 0, records = 0, batch = 0, decoded = false, by_known = distrust = false, stage = read_mib;
	given.pci = number, given.frame_us = frame_us, given.slow = crystal, given.hz = offset;
	cp[0] = cp[1] = 0, per_symbol = 0;
	memset(R->power, 0, sizeof(R->power)), memset(R->bad, 0, sizeof(R->bad));
	memset(&trace, 0, sizeof(trace)), memset(&result, 0, sizeof(result)), memset(&cell, 0, sizeof(cell));
	for (int k = 0; k < points; k++) R->wave[k][0] = (int16_t)lround(16384 * cos(2 * M_PI * k / points)), R->wave[k][1] = (int16_t)lround(16384 * sin(2 * M_PI * k / points));
	static const uint8_t with[3] = {0, 1, 4};
	for (int i = 0; i < 9; i++) sent_there(i < 3 ? 1 : 10 + (i - 3) / 3, with[i % 3], R->crs[i]);
	lte_pbch_res(pci, R->rk, R->rl);
	lte_conv_order(40, st, ix);
	for (int i = 0; i < 120; i++) R->order[i] = (uint8_t)(40 * st[i] + ix[i]);
	due.piece = 0;
}

uint32_t ident_next(uint32_t earliest)
{
	const struct piece *p = &pieces[due.piece];
	const double frame = 10000 * (1 + slow), at = p->subframe * frame / 10 + p->at + late;
	int32_t n = (int32_t)ceil(((double)(int32_t)(earliest - first_us) - at) / frame);
	if (due.piece) while ((first_sfn + n) & (group_frames - 1)) n++;
	due.frame = n;
	return first_us + (uint32_t)(int64_t)llround(n * frame + at);
}

enum ident_state ident_add(uint32_t began)
{
	const struct piece *p = &pieces[due.piece];
	const double frame = 10000 * (1 + slow), at = (double)(int32_t)(began - first_us) - due.frame * frame - p->subframe * frame / 10 - late;
	if (fabs(at - p->at) > 15 || !spectrum(p, at)) return trace.late++, trace.late > 40 ? ident_weak : ident_more;
	trace.late_us = (float)late;
	if (stage == read_mib) {
		unsigned m = 0;
		keep(&R->kept[records++]), trace.mib_records = records;
		const bool alone = records <= 2;
		if (!alone && records != 4 && records != 8 && records != most_kept) return ident_more;
		const bool last = records == most_kept;
		const int others = alone ? 1 : usual ? 4 : 3;
		for (int other = 0; other < others; other++) {
			settle(other);
			for (int k = 0; k < 4 * 72; k++) channel_at(k / 72, tones / 2 - 36 + k % 72, middle[k / 72][k % 72]);
			lte_gold((uint32_t)pci, R->gold, 1920);
			bool found = !distrust && find_known(alone ? records - 1 : 0, alone ? 1 : records, &m);
			if (!found) by_known = false;
			if (!found && alone) found = find_mib(records - 1, &m);
			else if (!found && (distrust || !known[0].ports || (last && !(usual && other == 1)))) found = find_any(0, records, &m), decoded = true;
			if (found) return follow_clock(), after_mib(m), ident_more;
			if (other == others - 1 && !alone) follow_clock();		/* a single record's delay may be anything */
		}
		if (!last) return ident_more;
		if (distrust || !known[0].ports || ++batch == batches) return ident_no_mib;
		records = 0, cp[0] = cp[1] = 0, memset(R->power, 0, sizeof(R->power));		/* once more, with others */
		return ident_more;
	}
	const bool clear = place_record(p);
	int way = -1;
	if (due.piece == 1) {
		static struct way w;
		take_control();
		region = R->control;
		bool found = find_grant(&w);
		if (stage == read_control) {
			trace.control_records++;
			for (int l = 0; l < 3; l++) for (int k = 0; k < tones; k++) for (int q = 0; q < 2; q++) R->controls[l][k][q] = fit16(R->controls[l][k][q] + R->control[l][k][q]);
			region = R->controls;
			if (!found && !(trace.control_records > 1 && (found = find_grant(&w)))) {
				if (trace.control_records < most_control) return ident_more;
				if (!by_known) return ident_silent;		/* else that may have been wrong */
				ident_begin(R, given.pci, given.frame_us, given.slow, given.hz), distrust = true;
				return ident_more;
			}
		}
		if (found) way = learn_way(&w);
	}
	if (due.piece == 1) {
		if (way >= 0) add_data(p, way);
		data.has[1] = true;		/* it was worth its record in any case */
	} else {
		trace.data_records++;
		if (!clear) data.has[due.piece] = true;
		else if (add_data(p, -1)) data.has[due.piece] = true, data.refused = 0;
		else if (++data.refused < 4) data.has[1] = false;		/* perhaps the next control region tells another way */
		else memset(data.has, 0, sizeof(data.has)), start_again();
	}
	for (due.piece = 1; due.piece < 5 && data.has[due.piece]; due.piece++) ;
	if (trace.control_records + trace.data_records > most_records) return ident_weak;
	if (due.piece < 5) return ident_more;
	if (read_message()) return ident_done;
	due.piece = 1;
	memset(data.has, 0, sizeof(data.has));
	if (++data.passes % 4 == 0) start_again();		/* something wrong may be in the sum */
	return ident_more;
}
