/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* The receiver's own disturbances, cut out of the spectrum of all snapshots: constant tones and the wandering zero point. */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "lte.h"

#define TWO_PI 6.283185307179586

void lte_fft(cf *x, int n, int sign)
{
	for (int i = 1, j = 0; i < n; i++) {
		int b = n >> 1;
		for (; j & b; b >>= 1) j ^= b;
		j ^= b;
		if (i < j) { const cf t = x[i]; x[i] = x[j], x[j] = t; }
	}
	static cf turns[2][8192];
	static int made[2];
	cf *turn = turns[sign > 0];
	if (made[sign > 0] != n) {
		for (int k = 0; k < n / 2; k++) turn[k] = (cf)cexp(sign * TWO_PI * I * k / n);
		made[sign > 0] = n;
	}
	for (int len = 2; len <= n; len <<= 1)
		for (int i = 0; i < n; i += len)
			for (int k = 0, half = len / 2; k < half; k++) {
				const cf a = x[i + k], w = turn[k * (n / len)], y = x[i + k + half];
				const cf b = (crealf(y) * crealf(w) - cimagf(y) * cimagf(w)) + I * (crealf(y) * cimagf(w) + cimagf(y) * crealf(w));
				x[i + k] = a + b, x[i + k + half] = a - b;
			}
}

static int by_value(const void *a, const void *b)
{
	const float x = *(const float *)a, y = *(const float *)b;
	return (x > y) - (x < y);
}

/* A tone is a line of one or two steps of the spectrum, LTE's narrowest structure one of its carriers, 15 kHz: a line stands out from what is
 * 4 to 6 steps beside it, on the average of the records and through a window that keeps it narrow. It goes, and around it what it spills without a window (falling with the
 * square of the distance) as long as that is not well below the noise. The zero point counts as a line in any case. */
struct lines snaps_clean(void)
{
	enum { near = 64 };
	struct lines found = {0};
	int n = 1;
	while (2 * n <= (int)snap_hdr.samples) n *= 2;
	if (n > 16384 || n < 1024) return found;
	cf *x = malloc(sizeof(cf) * (size_t)n);
	float *power = calloc((size_t)n, sizeof(float)), sorted[2 * near + 1];
	bool *out = calloc((size_t)n, 1);
	for (int i = 0; i < (int)snap_hdr.snaps; i += 4) {
		const struct snap s = snap_get(i);
		for (int k = 0; k < n; k++) x[k] = s.x[k] * (0.5f - 0.5f * cosf((float)TWO_PI * (float)k / (float)n));
		lte_fft(x, n, -1);
		for (int k = 0; k < n; k++) power[k] += crealf(x[k] * conjf(x[k]));
	}
	/* The average of the records scatters by this much; 8 times that is no chance */
	const float stands_out = 1 + 8 / sqrtf((float)((snap_hdr.snaps + 3) / 4));
	for (int k = 0; k < n; k++) {
		if (k && (power[k] < power[(k + 1) % n] || power[k] < power[(k + n - 1) % n])) continue;
		for (int d = -near; d <= near; d++) sorted[d + near] = power[(k + d + n) % n];
		qsort(sorted, 2 * near + 1, sizeof(float), by_value);
		float beside[2] = {0, 0};
		for (int d = 4; d <= 6; d++) beside[0] += power[(k + d) % n] / 3, beside[1] += power[(k + n - d) % n] / 3;
		const float middle = sorted[near] + 1e-9f, top = fmaxf(power[k], fmaxf(power[(k + 1) % n], power[(k + n - 1) % n]));
		if (k && top < stands_out * fmaxf(beside[0], beside[1])) continue;
		/* Window or not: a line 4 to 1, noise 8 to 3 */
		const int reach = 3 + (int)(sqrtf(4 * top / (0.3f * 8.0f / 3.0f * middle)) / (float)M_PI);
		for (int d = -reach; d <= reach && reach < n / 8; d++) out[(k + d + n) % n] = true;
		if (!k) continue;
		found.count++;
		double db = 10 * log10(top / middle), khz = (k < n / 2 ? k : k - n) * snap_get(0).fs / n / 1e3;
		for (int l = 0; l < lines_shown; l++)
			if (db > found.db[l]) {
				const double was = found.db[l], at = found.khz[l];
				found.db[l] = db, found.khz[l] = khz, db = was, khz = at;
			}
	}
	double all = 0, gone = 0;
	for (int k = 0; k < n; k++) all += power[k], gone += out[k] ? power[k] : 0, found.bins += out[k];
	found.share = gone / all;
	for (int b = 0; b < shape_steps; b++) {		/* the rest, from the lowest frequency to the highest */
		double sum = 0;
		int used = 0;
		for (int k = b * n / shape_steps; k < (b + 1) * n / shape_steps; k++) {
			const int at = (k + n / 2) % n;
			if (!out[at]) sum += power[at], used++;
		}
		found.shape[b] = used ? 10 * log10(sum / used / ((all - gone) / (n - found.bins + 1e-9))) : 0;
	}
	for (int i = 0; i < (int)snap_hdr.snaps; i++) {
		cf *all = (cf *)snap_get(i).x;
		memcpy(x, all, sizeof(cf) * (size_t)n);
		lte_fft(x, n, -1);
		for (int k = 0; k < n; k++) x[k] = out[k] ? 0 : x[k] / (float)n;
		lte_fft(x, n, 1);
		memcpy(all, x, sizeof(cf) * (size_t)n);
	}
	free(x), free(power), free(out);
	return found;
}
