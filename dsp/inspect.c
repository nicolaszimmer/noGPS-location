/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lte_inspect: what is in a file of snapshots, without looking for cells.
 *   lte_inspect [--fs Hz] file
 * One JSON line: the level (all, and the weakest and strongest tenth of the snapshots), the spectrum in ten equal bands from
 * the lowest frequency to the highest (dB), and whether LTE is there at all: its symbols begin with a copy of their end, 1/15 ms
 * earlier, whatever the cell. "lte": how far this correlation stands out from its surroundings; above 4 it is LTE. "cp": its size,
 * at most 0.067. "offset_hz": modulo 15 kHz, for a cell in the middle. "parts": the level in the five fifths of a snapshot, dB. */
#include <complex.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "lte.h"

enum { window = 64, bands = 10, side = 40, most = 200 };

struct part {
	double power[most], band[bands], fifth[5], re[2 * side + 1], im[2 * side + 1];
};

static void work(int job, int jobs, void *arg)
{
	struct part *p = (struct part *)arg + job;
	float hann[window];
	static cf turn[window];
	for (int k = 0; k < window; k++) hann[k] = 0.5f - 0.5f * cosf(2 * (float)M_PI * k / window), turn[k] = cexpf(-2 * (float)M_PI * I * k / window);
	for (int i = job; i < (int)snap_hdr.snaps && i < most; i += jobs) {
		const struct snap s = snap_get(i);
		for (int k = 0; k < s.n; k++) {
			const double e = crealf(s.x[k] * conjf(s.x[k]));
			p->power[i] += e / s.n;
			p->fifth[(long)k * 5 / s.n] += e;
		}
		for (int a = 0; a + window <= s.n; a += window)
			for (int f = 0; f < window; f++) {
				cf y = 0;
				for (int k = 0; k < window; k++) y += s.x[a + k] * hann[k] * turn[f * k % window];
				p->band[(f + window / 2) % window * bands / window] += crealf(y * conjf(y));
			}
		const int lag = (int)lround(s.fs / 15e3);
		for (int d = -side; d <= side; d++) {
			float re = 0, im = 0;
			const cf *x = s.x, *y = s.x + lag + d;
			for (int k = 0; k < s.n - lag - side; k++) {
				re += crealf(x[k]) * crealf(y[k]) + cimagf(x[k]) * cimagf(y[k]);
				im += crealf(x[k]) * cimagf(y[k]) - cimagf(x[k]) * crealf(y[k]);
			}
			p->re[d + side] += re, p->im[d + side] += im;
		}
	}
}

static int by_size(const void *a, const void *b)
{
	const double x = *(const double *)a, y = *(const double *)b;
	return (x > y) - (x < y);
}

int main(int argc, char **argv)
{
	double fs = 0;
	const char *path = NULL;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--fs") && i + 1 < argc) fs = atof(argv[++i]);
		else path = argv[i];
	}
	if (!path) return fprintf(stderr, "usage: lte_inspect [--fs Hz] file\n"), 2;
	snaps_load(path, fs, true);
	const int jobs = (int)sysconf(_SC_NPROCESSORS_ONLN), n = (int)snap_hdr.snaps < most ? (int)snap_hdr.snaps : most;
	struct part *all = shared_memory(sizeof(struct part) * (size_t)jobs), t = {0};
	run_jobs(jobs, work, all);
	for (int j = 0; j < jobs; j++) {
		for (int i = 0; i < n; i++) t.power[i] += all[j].power[i];
		for (int i = 0; i < bands; i++) t.band[i] += all[j].band[i];
		for (int i = 0; i < 5; i++) t.fifth[i] += all[j].fifth[i];
		for (int i = 0; i <= 2 * side; i++) t.re[i] += all[j].re[i], t.im[i] += all[j].im[i];
	}
	double mean = 0, around = 0, sum = 0, fifths = 0, best = 0;
	int at = side, others = 0;
	for (int i = 0; i < n; i++) mean += t.power[i] / n;
	for (int i = 0; i < bands; i++) sum += t.band[i] / bands;
	for (int i = 0; i < 5; i++) fifths += t.fifth[i] / 5;
	for (int i = 0; i <= 2 * side; i++) {
		const double c = hypot(t.re[i], t.im[i]);
		if (abs(i - side) <= 2 && c > best) best = c, at = i;
		if (abs(i - side) > 10) around += c * c, others++;
	}
	const struct snap s = snap_get(0);
	const double used = (double)(s.n - lround(s.fs / 15e3) - side) * n;
	qsort(t.power, (size_t)n, sizeof(double), by_size);
	printf("{\"snapshots\":%u,\"us\":%.0f,\"level\":%.1f,\"low\":%.1f,\"high\":%.1f,\"spectrum_db\":[", snap_hdr.snaps, s.n / s.fs * 1e6,
	       sqrt(mean), sqrt(t.power[n / 10]), sqrt(t.power[n - 1 - n / 10]));
	for (int i = 0; i < bands; i++) printf("%s%.1f", i ? "," : "", 10 * log10(t.band[i] / sum + 1e-9));
	printf("],\"parts_db\":[");
	for (int i = 0; i < 5; i++) printf("%s%.1f", i ? "," : "", 10 * log10(t.fifth[i] / fifths + 1e-9));
	printf("],\"lte\":%.1f,\"cp\":%.4f,\"offset_hz\":%.0f}\n", best / sqrt(around / others + 1e-12), best / used / (mean + 1e-12),
	       atan2(t.im[at], t.re[at]) / (2 * M_PI) * 15e3);
	return 0;
}
