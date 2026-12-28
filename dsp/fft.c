/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* fft1024_fwd() for NoModem's pss.c: 1024 points, forward, in place, natural order. Plain C, in place of the ESP32-S3's
 * assembly kernel. */
#include <math.h>

void fft1024_fwd(float *d)
{
	enum { n = 1024 };
	static float tw[n];
	static int ready;
	if (!ready) {
		for (int i = 0; i < n / 2; i++) {
			tw[2 * i] = (float)cos(-2.0 * M_PI * i / n);
			tw[2 * i + 1] = (float)sin(-2.0 * M_PI * i / n);
		}
		ready = 1;
	}
	for (int i = 1, j = 0; i < n; i++) {
		int b = n >> 1;
		for (; j & b; b >>= 1) j ^= b;
		j ^= b;
		if (i < j) {
			const float re = d[2 * i], im = d[2 * i + 1];
			d[2 * i] = d[2 * j], d[2 * i + 1] = d[2 * j + 1];
			d[2 * j] = re, d[2 * j + 1] = im;
		}
	}
	for (int len = 2; len <= n; len <<= 1) {
		const int half = len / 2, step = n / len;
		for (int i = 0; i < n; i += len) {
			float *a = d + 2 * i, *b = a + len;
			for (int k = 0; k < half; k++) {
				const float wr = tw[2 * k * step], wi = tw[2 * k * step + 1];
				const float re = b[2 * k] * wr - b[2 * k + 1] * wi, im = b[2 * k] * wi + b[2 * k + 1] * wr;
				b[2 * k] = a[2 * k] - re, b[2 * k + 1] = a[2 * k + 1] - im;
				a[2 * k] += re, a[2 * k + 1] += im;
			}
		}
	}
}
