/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* The master information block (36.211 6.6, 36.212 5.3.1, 36.331) out of one short snapshot: only the four PBCH symbols
 * have to be inside. Works on the samples as they are, at any rate: no resampling. */
#include <math.h>
#include <string.h>

#include "lte.h"

#define TWO_PI 6.283185307179586

void lte_gold(uint32_t c_init, uint8_t *c, int n)
{
	uint32_t x1 = 1, x2 = c_init;
	for (int i = 0; i < 1600 + n; i++) {
		if (i >= 1600) c[i - 1600] = (uint8_t)((x1 ^ x2) & 1U);
		x1 = (x1 >> 1) | (((x1 >> 3 ^ x1) & 1U) << 30);
		x2 = (x2 >> 1) | (((x2 >> 3 ^ x2 >> 2 ^ x2 >> 1 ^ x2) & 1U) << 30);
	}
}

void lte_crs(int pci, int ns, int l, cf r[12])
{
	uint8_t c[2 * 220];
	lte_gold(1024U * (uint32_t)(7 * (ns + 1) + l + 1) * (uint32_t)(2 * pci + 1) + (uint32_t)(2 * pci + 1), c, 440);
	for (int m = 0; m < 12; m++) { /* the middle 6 of 110 resource blocks */
		const int i = 2 * (104 + m);
		r[m] = ((1 - 2 * c[i]) + I * (1 - 2 * c[i + 1])) * (float)M_SQRT1_2;
	}
}

int lte_crs_first(int pci, int p, int ns, int l)
{
	int v;
	if (p < 2 && l == 0) v = p ? 3 : 0;
	else if (p < 2 && l == 4) v = p ? 0 : 3;
	else if (p == 2 && l == 1) v = 3 * (ns % 2);
	else if (p == 3 && l == 1) v = 3 + 3 * (ns % 2);
	else return -1;
	return (v + pci) % 6;
}

int lte_pbch_res(int pci, uint8_t k[240], uint8_t l[240])
{
	int n = 0;
	for (int s = 0; s < 4; s++)
		for (int i = 0; i < 72; i++) {
			if (s < 2 && i % 3 == pci % 3) continue; /* the CRS of four ports, always */
			k[n] = (uint8_t)i;
			l[n++] = (uint8_t)s;
		}
	return n;
}

static unsigned port_mask(int ports) { return ports == 1 ? 0 : ports == 2 ? 0xffffU : 0x5555U; }

static unsigned crc16(const uint8_t *bits) { return lte_crc(bits, 24, 0x1021, 16); }

void lte_pbch_encode(unsigned mib24, int ports, int pci, uint8_t e[1920])
{
	uint8_t bits[40], d[3][40], st[120], ix[120], c[1920], *ds[3] = {d[0], d[1], d[2]};
	for (int i = 0; i < 24; i++) bits[i] = (uint8_t)(mib24 >> (23 - i) & 1U);
	const unsigned crc = crc16(bits) ^ port_mask(ports);
	for (int i = 0; i < 16; i++) bits[24 + i] = (uint8_t)(crc >> (15 - i) & 1U);
	lte_conv_encode(bits, 40, ds);
	lte_conv_order(40, st, ix);
	lte_gold((uint32_t)pci, c, 1920);
	for (int i = 0; i < 1920; i++) e[i] = d[st[i % 120]][ix[i % 120]] ^ c[i];
}

/* The 72 middle subcarriers of the symbol whose useful part starts at t_us: a DFT over 66.7 us that begins 1 us early,
 * inside the cyclic prefix; phases as if it began on time. */
static bool tones72(const struct snap *s, double t_us, double f_hz, cf y[72])
{
	const double t0 = (t_us - 1.0) * 1e-6, ts = 1.0 / s->fs;
	const int a = (int)ceil(t0 * s->fs), n = (int)floor(s->fs / 15000.0 + 0.5);
	if (a < 0 || a + n > s->n) return false;
	static cf z[4096];
	if (n > 4096) return false;
	/* The carrier first, then each tone by a rotation. */
	const double w0 = -TWO_PI * f_hz * ts;
	const double complex rot0 = cexp(I * w0);
	double complex p = cexp(-I * TWO_PI * f_hz * a * ts);
	for (int i = 0; i < n; i++, p *= rot0) z[i] = s->x[a + i] * (cf)p;
	for (int k = 0; k < 72; k++) {
		const double f = 15000.0 * (k < 36 ? k - 36 : k - 35);
		const cf step = (cf)cexp(-I * TWO_PI * f * ts * 4.0), one = (cf)cexp(-I * TWO_PI * f * ts);
		cf r[4], sum[4] = {0};
		r[0] = (cf)cexp(-I * TWO_PI * f * (a * ts - t_us * 1e-6));
		for (int j = 1; j < 4; j++) r[j] = r[j - 1] * one;
		int i = 0;
		for (; i + 4 <= n; i += 4)
			for (int j = 0; j < 4; j++) {
				sum[j] += z[i + j] * r[j];
				r[j] *= step;
			}
		for (int j = 0; i + j < n; j++) sum[j] += z[i + j] * r[j];
		y[k] = (sum[0] + sum[1] + sum[2] + sum[3]) / (float)n;
	}
	return true;
}

static float tone_pos(int k) { return (float)(k < 36 ? k - 36 : k - 35); }	/* in subcarriers from the carrier */

struct pilots {
	int n;
	float at[24];
	cf h[24];
};

static void add_pilots(struct pilots *p, const cf y[72], int pci, int port, int ns, int l, cf turn)
{
	cf r[12];
	const int first = lte_crs_first(pci, port, ns, l);
	if (first < 0) return;
	lte_crs(pci, ns, l, r);
	for (int m = 0; m < 12; m++) {
		const int k = first + 6 * m;
		p->at[p->n] = tone_pos(k);
		p->h[p->n++] = y[k] * conjf(r[m]) * turn;
	}
}

bool lte_mib(const struct snap *s, double t0_us, double f_hz, int pci, struct mib *out)
{
	cf y[5][72];
	for (int l = 0; l < 4; l++)
		if (!tones72(s, t0_us + sym_us(1, l), f_hz, y[l])) return false;
	const bool fifth = tones72(s, t0_us + sym_us(1, 4), f_hz, y[4]);	/* two more rows of CRS, if inside */

	/* The offset left over, from the CRS of symbols 0 and 4 (285 us apart). Port 0 sits on other tones in the two:
	 * compare each pilot with the mean of its neighbours. */
	float w = 0;		/* rad per symbol */
	if (fifth) {
		cf acc = 0;
		for (int port = 0; port < 2; port++) {
			struct pilots a = {0}, b = {0};
			add_pilots(&a, y[0], pci, port, 1, 0, 1);
			add_pilots(&b, y[4], pci, port, 1, 4, 1);
			const int up = b.at[0] > a.at[0] ? 0 : 1;	/* b's pilot i - 1 + up and i + up enclose a's i */
			for (int i = 1 - up; i + up < 12; i++) acc += conjf(a.h[i]) * (b.h[i - 1 + up] + b.h[i + up]);
		}
		w = cargf(acc) / 4.0f;
	}

	struct pilots p[4] = {{0}};
	for (int port = 0; port < 4; port++) {
		if (port < 2) {
			add_pilots(&p[port], y[0], pci, port, 1, 0, 1);
			if (fifth) add_pilots(&p[port], y[4], pci, port, 1, 4, cexpf(-I * 4.0f * w));
		} else {
			add_pilots(&p[port], y[1], pci, port, 1, 1, cexpf(-I * w));
		}
	}
	/* The delay (a phase slope over the tones), from pilots 6 apart; taken out before the smoothing. */
	cf acc = 0;
	for (int port = 0; port < 2; port++)
		for (int i = 0; i + 1 < p[port].n; i++)
			if (i != 11) acc += p[port].h[i + 1] * conjf(p[port].h[i]) * (p[port].at[i + 1] - p[port].at[i] == 6.0f);
	const float slope = cargf(acc) / 6.0f;
	cf h[4][72];
	for (int port = 0; port < 4; port++)
		for (int k = 0; k < 72; k++) {
			cf sum = 0;
			float ws = 0;
			for (int i = 0; i < p[port].n; i++) {
				const float d = fabsf(p[port].at[i] - tone_pos(k)), g = 12.0f - d;
				if (g <= 0) continue;
				sum += g * p[port].h[i] * cexpf(-I * slope * p[port].at[i]);
				ws += g;
			}
			h[port][k] = sum / ws * cexpf(I * slope * tone_pos(k));
		}

	uint8_t rk[240], rl[240], st[120], ix[120], c[1920];
	lte_pbch_res(pci, rk, rl);
	lte_conv_order(40, st, ix);
	lte_gold((uint32_t)pci, c, 1920);
	cf r[240];
	for (int i = 0; i < 240; i++) r[i] = y[rl[i]][rk[i]] * cexpf(-I * w * (float)rl[i]);

	static const int try_ports[3] = {2, 1, 4};
	for (int t = 0; t < 3; t++) {
		const int ports = try_ports[t];
		float soft[480];
		for (int i = 0; i < 240; i += 2) {
			cf x0, x1;
			if (ports == 1) {
				x0 = conjf(h[0][rk[i]]) * r[i];
				x1 = conjf(h[0][rk[i + 1]]) * r[i + 1];
			} else { /* transmit diversity: ports 0 and 1; with four, 0 and 2, then 1 and 3, in turns */
				const int a = ports == 4 ? i / 2 % 2 : 0, b = ports == 4 ? a + 2 : 1;
				const cf ha = (h[a][rk[i]] + h[a][rk[i + 1]]) * 0.5f, hb = (h[b][rk[i]] + h[b][rk[i + 1]]) * 0.5f;
				x0 = conjf(ha) * r[i] + hb * conjf(r[i + 1]);
				x1 = conjf(ha) * r[i + 1] - hb * conjf(r[i]);
			}
			soft[2 * i] = crealf(x0), soft[2 * i + 1] = cimagf(x0);
			soft[2 * i + 2] = crealf(x1), soft[2 * i + 3] = cimagf(x1);
		}
		for (int phase = 0; phase < 4; phase++) { /* the frame's place in the 40 ms */
			float llr[3][40] = {{0}};
			for (int i = 0; i < 480; i++)
				llr[st[i % 120]][ix[i % 120]] += c[480 * phase + i] ? -soft[i] : soft[i];
			const float *const streams[3] = {llr[0], llr[1], llr[2]};
			uint8_t bits[40];
			lte_conv_decode(streams, 40, bits);
			unsigned m = 0, crc = 0;
			for (int i = 0; i < 24; i++) m = m << 1 | bits[i];
			for (int i = 24; i < 40; i++) crc = crc << 1 | bits[i];
			if (crc != (crc16(bits) ^ port_mask(ports))) continue;
			static const int prb[8] = {6, 15, 25, 50, 75, 100, 0, 0};
			if (!prb[m >> 21]) continue;
			uint8_t e[1920];
			int same = 0;
			lte_pbch_encode(m, ports, pci, e);
			for (int i = 0; i < 480; i++) same += (soft[i] < 0) == e[480 * phase + i];
			if (same < 480 * 0.65) continue; /* 480 random bits reach the CRC now and then, not this */
			*out = (struct mib){.nprb = prb[m >> 21], .ports = ports, .phich_ext = m >> 20 & 1U,
					    .phich_res = (int)(m >> 18 & 3U), .sfn = (int)((m >> 10 & 0xffU) << 2) + phase,
					    .raw = m, .agree = (float)same / 480.0f};
			return true;
		}
	}
	return false;
}
