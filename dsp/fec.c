/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* LTE's error correction (36.212 5.1): CRC, the tail-biting convolutional code of MIB and control channel, the turbo code
 * of the data channel. */
#include <math.h>
#include <string.h>

#include "lte.h"

uint32_t lte_crc(const uint8_t *bits, int n, uint32_t poly, int width)
{
	uint32_t crc = 0;
	for (int i = 0; i < n; i++) {
		const uint32_t b = bits[i] ^ (crc >> (width - 1) & 1U);
		crc = (crc << 1 & ((1U << width) - 1U)) ^ (b ? poly : 0);
	}
	return crc;
}

/* ---- the convolutional code, rate 1/3, 64 states ---- */
static const unsigned gen[3] = {0133, 0171, 0165};	/* the newest bit is the highest */

void lte_conv_encode(const uint8_t *bits, int n, uint8_t *d[3])
{
	unsigned st = 0;	/* the last six bits, newest highest */
	for (int i = n - 6; i < n; i++) st = st >> 1 | (unsigned)bits[i] << 5;
	for (int i = 0; i < n; i++) {
		const unsigned reg = (unsigned)bits[i] << 6 | st;
		for (int g = 0; g < 3; g++) d[g][i] = (uint8_t)(__builtin_popcount(reg & gen[g]) & 1);
		st = reg >> 1;
	}
}

int lte_conv_order(int n, uint8_t *stream, uint8_t *index)
{
	static const uint8_t perm[32] = {1, 17, 9, 25, 5, 21, 13, 29, 3, 19, 11, 27, 7, 23, 15, 31,
					 0, 16, 8, 24, 4, 20, 12, 28, 2, 18, 10, 26, 6, 22, 14, 30};
	const int rows = (n + 31) / 32, fill = 32 * rows - n;
	int m = 0;
	for (int g = 0; g < 3; g++)
		for (int c = 0; c < 32; c++)
			for (int row = 0; row < rows; row++) {
				const int i = 32 * row + perm[c] - fill;
				if (i < 0) continue;
				stream[m] = (uint8_t)g;
				index[m++] = (uint8_t)i;
			}
	return m;
}

/* Tail-biting Viterbi: three times round, the middle one counts. llr > 0: bit 0. */
void lte_conv_decode(const float *const llr[3], int n, uint8_t *bits)
{
	enum { turns = 3 };
	float m[64] = {0}, next[64];
	uint8_t from[turns * LTE_CONV_MAX][64];
	for (int t = 0; t < turns * n; t++) {
		const int i = t % n;
		for (int s = 0; s < 64; s++) {	/* s: the state after the bit s >> 5 */
			float best = -1e30f;
			for (unsigned old = 0; old < 2; old++) {
				const unsigned prev = ((unsigned)s << 1 & 63U) | old, reg = (unsigned)(s >> 5) << 6 | prev;
				float v = m[prev];
				for (int g = 0; g < 3; g++) v += __builtin_popcount(reg & gen[g]) & 1 ? -llr[g][i] : llr[g][i];
				if (v > best) best = v, from[t][s] = (uint8_t)prev;
			}
			next[s] = best;
		}
		memcpy(m, next, sizeof(m));
	}
	int s = 0;
	for (int k = 1; k < 64; k++)
		if (m[k] > m[s]) s = k;
	for (int t = turns * n - 1; t >= n; t--) {
		if (t < 2 * n) bits[t - n] = (uint8_t)(s >> 5);
		s = from[t][s];
	}
}

/* ---- the turbo code, one code block up to 2240 bits (the largest SIB1) ---- */
/* The interleaver's f1 and f2 for K = 40, 48, ... 512, 528, ... 1024, 1056, ... 2048, 2112, 2176, 2240 (table 5.1.3-3; from
 * srsRAN's tc_interl_lte.c, Copyright (C) 2013-2026 Software Radio Systems Limited, AGPL-3.0-or-later). */
static const uint16_t f1[] = {
	3, 7, 19, 7, 7, 11, 5, 11, 7, 41, 103, 15, 9, 17, 9, 21, 101, 21, 57, 23, 13, 27, 11, 27, 85, 29, 33, 15, 17,
	33, 103, 19, 19, 37, 19, 21, 21, 115, 193, 21, 133, 81, 45, 23, 243, 151, 155, 25, 51, 47, 91, 29, 29, 247,
	29, 89, 91, 157, 55, 31, 17, 35, 227, 65, 19, 37, 41, 39, 185, 43, 21, 155, 79, 139, 23, 217, 25, 17, 127, 25,
	239, 17, 137, 215, 29, 15, 147, 29, 59, 65, 55, 31, 17, 171, 67, 35, 19, 39, 19, 199, 21, 211, 21, 43, 149,
	45, 49, 71, 13, 17, 25, 183, 55, 127, 27, 29, 29, 57, 45, 31, 59, 185, 113, 31, 17, 171, 209,
};
static const uint16_t f2[] = {
	10, 12, 42, 16, 18, 20, 22, 24, 26, 84, 90, 32, 34, 108, 38, 120, 84, 44, 46, 48, 50, 52, 36, 56, 58, 60, 62,
	32, 198, 68, 210, 36, 74, 76, 78, 120, 82, 84, 86, 44, 90, 46, 94, 48, 98, 40, 102, 52, 106, 72, 110, 168,
	114, 58, 118, 180, 122, 62, 84, 64, 66, 68, 420, 96, 74, 76, 234, 80, 82, 252, 86, 44, 120, 92, 94, 48, 98,
	80, 102, 52, 106, 48, 110, 112, 114, 58, 118, 60, 122, 124, 84, 64, 66, 204, 140, 72, 74, 76, 78, 240, 82,
	252, 86, 88, 60, 92, 846, 48, 28, 80, 102, 104, 954, 96, 110, 112, 114, 116, 354, 120, 610, 124, 420, 64, 66,
	136, 420,
};

int lte_turbo_size(int bits)
{
	if (bits <= 40) return 40;
	const int step = bits <= 512 ? 8 : bits <= 1024 ? 16 : bits <= 2048 ? 32 : 64;
	const int k = (bits + step - 1) / step * step;
	return k <= LTE_TURBO_MAX ? k : -1;
}

/* f1 and f2 of the interleaver for k bits */
void lte_turbo_mix(int k, int *a, int *b)
{
	const int i = k <= 512 ? (k - 40) / 8 : k <= 1024 ? 60 + (k - 528) / 16 : k <= 2048 ? 92 + (k - 1056) / 32 : 124 + (k - 2112) / 64;
	*a = f1[i], *b = f2[i];
}

static void interleaver(int k, int *pi)
{
	int a, b;
	lte_turbo_mix(k, &a, &b);
	for (int n = 0; n < k; n++) pi[n] = (int)(((int64_t)a * n + (int64_t)b * n * n) % k);
}

int lte_turbo_at(int k, int filler, int i)
{
	static const uint8_t perm[32] = {0, 16, 8, 24, 4, 20, 12, 28, 2, 18, 10, 26, 6, 22, 14, 30,
					 1, 17, 9, 25, 5, 21, 13, 29, 3, 19, 11, 27, 7, 23, 15, 31};
	const int d = k + 4, rows = (d + 31) / 32, kp = 32 * rows, fill = kp - d;
	const int stream = i < kp ? 0 : 1 + (i - kp) % 2, j = stream ? (i - kp) / 2 : i, c = perm[j / rows] + 32 * (j % rows);
	const int at = (stream == 2 ? (c + 1) % kp : c) - fill;
	return at < (stream == 2 ? 0 : filler) ? -1 : 3 * at + stream;
}

int lte_turbo_begin(int k, int rv, int *length)
{
	const int rows = (k + 4 + 31) / 32;
	*length = 3 * 32 * rows;
	return rows * (2 * ((*length + 8 * rows - 1) / (8 * rows)) * rv + 2);
}

int lte_turbo_order(int k, int filler, int rv, int32_t *place)
{
	int length, n = 0;
	const int begin = lte_turbo_begin(k, rv, &length);
	for (int i = 0; i < length; i++) {
		const int p = lte_turbo_at(k, filler, (begin + i) % length);
		if (p >= 0) place[n++] = p;
	}
	return n;
}

/* One of the two encoders: feedback 1 + D^2 + D^3, parity 1 + D + D^3. State: the newest bit is bit 2. */
static inline int step(int st, int u, int *z)
{
	const int s1 = st >> 2, s2 = st >> 1 & 1, s3 = st & 1, d = u ^ s2 ^ s3;
	*z = d ^ s1 ^ s3;
	return d << 2 | st >> 1;
}

void lte_turbo_encode(const uint8_t *c, int k, uint8_t *d)
{
	int pi[LTE_TURBO_MAX], z, sa = 0, sb = 0;
	uint8_t tail[2][6];
	interleaver(k, pi);
	for (int i = 0; i < k; i++) {
		sa = step(sa, c[i], &z);
		d[3 * i] = c[i], d[3 * i + 1] = (uint8_t)z;
		sb = step(sb, c[pi[i]], &z);
		d[3 * i + 2] = (uint8_t)z;
	}
	for (int e = 0; e < 2; e++) {
		int *s = e ? &sb : &sa;
		for (int i = 0; i < 3; i++) { /* the input that empties the register */
			const int u = (*s >> 1 & 1) ^ (*s & 1);
			*s = step(*s, u, &z);
			tail[e][2 * i] = (uint8_t)u, tail[e][2 * i + 1] = (uint8_t)z;
		}
	}
	for (int e = 0; e < 2; e++)
		for (int i = 0; i < 6; i++) d[3 * k + 6 * e + i] = tail[e][i];
}

/* Max-log-MAP over one encoder. l*: > 0 for bit 0. out: what the code adds to the input's and the other's knowledge. */
static void siso(const float *lx, const float *lz, const float *la, int k, float *out)
{
	static float alpha[LTE_TURBO_MAX + 4][8];
	static int8_t to[8][2], par[8][2];
	static bool ready;
	if (!ready) {
		for (int s = 0; s < 8; s++)
			for (int u = 0; u < 2; u++) {
				int z;
				to[s][u] = (int8_t)step(s, u, &z);
				par[s][u] = (int8_t)z;
			}
		ready = true;
	}
	for (int s = 0; s < 8; s++) alpha[0][s] = s ? -1e20f : 0;
	for (int i = 0; i < k; i++) {
		float *next = alpha[i + 1], top = -1e30f;
		for (int s = 0; s < 8; s++) next[s] = -1e30f;
		const float x = (lx[i] + la[i]) * 0.5f, z = lz[i] * 0.5f;
		for (int s = 0; s < 8; s++)
			for (int u = 0; u < 2; u++) {
				const float v = alpha[i][s] + (u ? -x : x) + (par[s][u] ? -z : z);
				if (v > next[to[s][u]]) next[to[s][u]] = v;
			}
		for (int s = 0; s < 8; s++) top = next[s] > top ? next[s] : top;
		for (int s = 0; s < 8; s++) next[s] -= top;
	}
	float beta[8], prev[8];
	for (int s = 0; s < 8; s++) beta[s] = s ? -1e20f : 0;
	for (int i = k + 2; i >= 0; i--) {
		const bool tail = i >= k;
		const float x = (lx[i] + (tail ? 0 : la[i])) * 0.5f, z = lz[i] * 0.5f;
		float best[2] = {-1e30f, -1e30f}, top = -1e30f;
		for (int s = 0; s < 8; s++) {
			prev[s] = -1e30f;
			for (int u = 0; u < 2; u++) {
				if (tail && u != ((s >> 1 & 1) ^ (s & 1))) continue;
				const float v = beta[to[s][u]] + (u ? -x : x) + (par[s][u] ? -z : z);
				if (v > prev[s]) prev[s] = v;
				if (!tail && alpha[i][s] + v > best[u]) best[u] = alpha[i][s] + v;
			}
			top = prev[s] > top ? prev[s] : top;
		}
		if (!tail) out[i] = best[0] - best[1] - lx[i] - la[i];
		for (int s = 0; s < 8; s++) beta[s] = prev[s] - top;
	}
}

bool lte_turbo_decode(const float *d, int k, int filler, uint8_t *c)
{
	static float x1[LTE_TURBO_MAX + 3], z1[LTE_TURBO_MAX + 3], x2[LTE_TURBO_MAX + 3], z2[LTE_TURBO_MAX + 3];
	static float a1[LTE_TURBO_MAX], a2[LTE_TURBO_MAX], e[LTE_TURBO_MAX];
	int pi[LTE_TURBO_MAX];
	interleaver(k, pi);
	float peak = 1;
	for (int i = 0; i < 3 * k; i++) peak = fabsf(d[i]) > peak ? fabsf(d[i]) : peak;
	for (int i = 0; i < k; i++) { /* the fillers are known: zeros */
		x1[i] = i < filler ? 8 * peak : d[3 * i];
		z1[i] = i < filler ? 8 * peak : d[3 * i + 1];
		z2[i] = d[3 * i + 2];
	}
	for (int i = 0; i < k; i++) x2[i] = x1[pi[i]];
	for (int i = 0; i < 3; i++) {
		x1[k + i] = d[3 * k + 2 * i], z1[k + i] = d[3 * k + 2 * i + 1];
		x2[k + i] = d[3 * k + 6 + 2 * i], z2[k + i] = d[3 * k + 7 + 2 * i];
	}
	memset(a1, 0, sizeof(a1));
	for (int turn = 0; turn < 8; turn++) {
		siso(x1, z1, a1, k, e);
		for (int i = 0; i < k; i++) a2[i] = 0.75f * e[pi[i]];
		siso(x2, z2, a2, k, e);
		for (int i = 0; i < k; i++) a1[pi[i]] = 0.75f * e[i];
		for (int i = 0; i < k; i++) c[pi[i]] = x2[i] + a2[i] + e[i] < 0;
		if (lte_crc(c + filler, k - filler, 0x864cfb, 24) != 0) continue;
		for (int i = filler; i < k; i++)
			if (c[i]) return true;	/* nothing but zeros has a right CRC, too */
	}
	return false;
}
