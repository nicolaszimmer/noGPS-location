/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "decode.h"

#include <stdlib.h>
#include <string.h>

/* ---- the convolutional code: rate 1/3, 64 states ---- */

/* All three generators use the newest and the oldest bit. So of the four ways through a pair of states two say one thing and two the opposite. */
void conv_decode(const int16_t *soft, int n, uint8_t *bits)
{
	enum { turns = 3 };
	static const uint8_t gen[3] = {0133, 0171, 0165};
	static uint8_t says[32];
	static uint32_t from[turns * LTE_CONV_MAX][2];
	static int32_t metric[2][64];
	if (!says[1])
		for (unsigned j = 0; j < 32; j++)
			for (int g = 0; g < 3; g++) says[j] |= (uint8_t)((__builtin_popcount(j << 1 & gen[g]) & 1) << g);
	int32_t *now = metric[0], *next = metric[1];
	memset(metric, 0, sizeof(metric));
	for (int t = 0, i = 0; t < turns * n; t++) {
		const int32_t a = soft[i], b = soft[n + i], c = soft[2 * n + i];
		const int32_t gain[8] = {a + b + c, -a + b + c, a - b + c, -a - b + c, a + b - c, -a + b - c, a - b - c, -a - b - c};
		uint32_t low = 0, high = 0;
		for (int j = 0; j < 32; j++) {
			const int32_t g = gain[says[j]], p = now[2 * j], q = now[2 * j + 1];
			const int32_t p0 = p + g, q0 = q - g, p1 = p - g, q1 = q + g;
			if (q0 > p0) next[j] = q0, low |= 1u << j; else next[j] = p0;
			if (q1 > p1) next[j + 32] = q1, high |= 1u << j; else next[j + 32] = p1;
		}
		from[t][0] = low, from[t][1] = high;
		int32_t *const was = now;
		now = next, next = was;
		if (++i == n) i = 0;
	}
	unsigned s = 0;
	for (unsigned k = 1; k < 64; k++) if (now[k] > now[s]) s = k;
	for (int t = turns * n - 1; t >= n; t--) {
		if (t < 2 * n) bits[t - n] = (uint8_t)(s >> 5);
		s = (s << 1 & 63) | (from[t][s >> 5] >> (s & 31) & 1);
	}
}

/* ---- the turbo code ---- */
enum { lowest = -16000, most = 6000 };		/* of the 16 bits; what one half may tell the other */

/* The way through the eight states: with a 0 to to[s], and what the parity says; with a 1 to the other of the pair, parity the opposite */
static const uint8_t to[8] = {0, 4, 5, 1, 2, 6, 7, 3}, one[8] = {4, 0, 1, 5, 6, 2, 3, 7}, parity[8] = {0, 0, 1, 1, 1, 1, 0, 0};

/* One of the two halves (max-log-MAP): x: the bits with what the other half knows of them, z: parity, both of k + 3. extra: what this half adds. */
static void half(int16_t (*before)[8], const int16_t *x, const int16_t *known, const uint16_t *mixed, const int16_t *tail, const int16_t *z, int k, int16_t *extra)
{
#define X(i) (mixed ? x[mixed[i]] + known[mixed[i]] : x[i] + known[i])
	int32_t a[8] = {0, lowest, lowest, lowest, lowest, lowest, lowest, lowest}, b[8];
	for (int i = 0; i < k; i++) {
		const int32_t u = X(i) / 2, v = z[i] / 2;
		int32_t top = -1000000;
		for (int s = 0; s < 8; s++) before[i][s] = (int16_t)a[s];
		for (int s = 0; s < 8; s++) b[s] = -1000000;
		for (int s = 0; s < 8; s++) {
			const int32_t g = parity[s] ? u - v : u + v, zero = a[s] + g, not = a[s] - g;
			if (zero > b[to[s]]) b[to[s]] = zero;
			if (not > b[one[s]]) b[one[s]] = not;
		}
		for (int s = 0; s < 8; s++) if (b[s] > top) top = b[s];
		for (int s = 0; s < 8; s++) a[s] = b[s] - top < lowest ? lowest : b[s] - top;
	}
	for (int s = 0; s < 8; s++) a[s] = s ? lowest : 0;
	for (int i = k + 2; i >= k; i--) {	/* the bits that empty the register */
		const int32_t u = tail[i - k] / 2, v = z[i] / 2;
		int32_t top = -1000000;
		for (int s = 0; s < 8; s++) {
			const int32_t g = parity[s] ? u - v : u + v;
			b[s] = (s >> 1 ^ s) & 1 ? a[one[s]] - g : a[to[s]] + g;
			if (b[s] > top) top = b[s];
		}
		for (int s = 0; s < 8; s++) a[s] = b[s] - top < lowest ? lowest : b[s] - top;
	}
	for (int i = k - 1; i >= 0; i--) {
		const int32_t in = X(i), u = in / 2, v = z[i] / 2;
		const int16_t *const f = before[i];
		int32_t top = -1000000, best0 = -1000000, best1 = -1000000;
		for (int s = 0; s < 8; s++) {
			const int32_t g = parity[s] ? u - v : u + v, zero = a[to[s]] + g, not = a[one[s]] - g;
			if (f[s] + zero > best0) best0 = f[s] + zero;
			if (f[s] + not > best1) best1 = f[s] + not;
			b[s] = zero > not ? zero : not;
			if (b[s] > top) top = b[s];
		}
		const int32_t e = best0 - best1 - in;
		extra[i] = (int16_t)(e > most ? most : e < -most ? -most : e);
		for (int s = 0; s < 8; s++) a[s] = b[s] - top < lowest ? lowest : b[s] - top;
	}
#undef X
}

bool turbo_decode(struct turbo *t, const int32_t *d, int k, int filler)
{
	int f1, f2;
	int64_t sum = 0;
	for (int i = 0; i < 3 * (k + 4); i++) sum += llabs((long long)d[i]);
	const int32_t mean = (int32_t)(sum / (3 * (k + 4))) + 1;
	/* To 128 on average, 2000 at most */
	lte_turbo_mix(k, &f1, &f2);
	/* mixed[i] = (f1 i + f2 i i) mod k, step by step */
	for (int i = 0, at = 0, step = (f1 + f2) % k; i < k; i++) {
		t->mixed[i] = (uint16_t)at;
		at += step, step += 2 * f2 % k;
		if (at >= k) at -= k;
		if (step >= k) step -= k;
	}
	int16_t tail[2][3];
	for (int i = 0; i < 3 * (k + 4); i++) {
		const int32_t s = (int32_t)(((int64_t)d[i] * 128) / mean), v = s > 2000 ? 2000 : s < -2000 ? -2000 : s;
		if (i < 3 * k) *(i % 3 ? &t->z[i % 3 - 1][i / 3] : &t->x[i / 3]) = (int16_t)(i / 3 < filler && i % 3 < 2 ? 4000 : v);	/* the fillers are known: zeros */
		else {
			const int e = (i - 3 * k) / 6, j = (i - 3 * k) % 6;
			*(j & 1 ? &t->z[e][k + j / 2] : &tail[e][j / 2]) = (int16_t)v;
		}
	}
	memset(t->known, 0, sizeof(t->known));
	for (int turn = 0; turn < 8; turn++) {
		half(t->before, t->x, t->known, NULL, tail[0], t->z[0], k, t->extra);
		for (int i = 0; i < k; i++) t->extra[i] = (int16_t)(t->extra[i] * 3 / 4);
		half(t->before, t->x, t->extra, t->mixed, tail[1], t->z[1], k, t->known);
		/* t->known is in the mixed order now: back, and the bits */
		for (int i = 0; i < k; i++) {
			const int at = t->mixed[i];
			t->c[at] = t->x[at] + t->extra[at] + t->known[i] < 0;
			t->before[i][0] = t->known[i];
		}
		for (int i = 0; i < k; i++) t->known[t->mixed[i]] = (int16_t)(t->before[i][0] * 3 / 4);
		if (lte_crc(t->c + filler, k - filler, 0x864cfb, 24)) continue;
		for (int i = filler; i < k; i++) if (t->c[i]) return true;	/* nothing but zeros has a right checksum, too */
	}
	return false;
}
