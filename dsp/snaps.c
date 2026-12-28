/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* What the searches share: the file of snapshots, the front end that brings any sample rate to 1 MS/s, sync symbols, work in
 * several processes. */
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "cell_search.h"
#include "lte.h"

#define TWO_PI 6.283185307179586

struct snap_header snap_hdr;
static cf *all;			/* every snapshot, mean removed */
static double rate;

void snaps_rate(double fs) { rate = fs; }

struct snap snap_get(int i) { return (struct snap){all + (size_t)i * snap_hdr.samples, (int)snap_hdr.samples, rate}; }

void snap_mix(const struct snap *s, double hz, cf *out)
{
	const double w = -TWO_PI * hz / s->fs;
	const cf step = (cf)cexp(I * w * 4);
	for (int i = 0; i < s->n;) {
		cf p[4];
		for (int j = 0; j < 4; j++) p[j] = (cf)cexp(I * fmod(w * (i + j), TWO_PI));
		const int end = i + 256 < s->n ? i + 256 : s->n;
		for (; i + 4 <= end; i += 4)
			for (int j = 0; j < 4; j++) {
				out[i + j] = s->x[i + j] * p[j];
				p[j] *= step;
			}
		for (int j = 0; i < end; i++, j++) out[i] = s->x[i] * p[j];
	}
}

/* To 1 MS/s with a triangle of +-1 us: the response pss.c expects (NoModem's CIC2 / 16 at 16 MS/s has the same shape).
 * Output sample k is the signal at 1 + shift_us + k us. */
int snap_decimate(const cf *x, int n, double rate, double shift_us, float *out, int max)
{
	const double per_us = rate * 1e-6;
	int k = 0;
	for (; k < max; k++) {
		const double mid = (1.0 + shift_us + k) * per_us;
		const int a = (int)ceil(mid - per_us), b = (int)floor(mid + per_us);
		if (b >= n) break;
		float re = 0, im = 0, w = (float)(1.0 - (mid - a) / per_us);
		const float dw = (float)(1.0 / per_us);
		int i = a < 0 ? 0 : a;
		for (; i <= mid; i++, w += dw) re += w * crealf(x[i]), im += w * cimagf(x[i]);
		w = (float)(1.0 - (i - mid) / per_us);
		for (; i <= b; i++, w -= dw) re += w * crealf(x[i]), im += w * cimagf(x[i]);
		out[2 * k] = re * dw;
		out[2 * k + 1] = im * dw;
	}
	return k;
}

void *shared_memory(size_t size)
{
	void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (p == MAP_FAILED) perror("mmap"), exit(1);
	return p;
}

/* Runs work(0..jobs-1) in processes (pss.c keeps its state in globals). */
void run_jobs(int jobs, void (*work)(int job, int jobs, void *arg), void *arg)
{
	fflush(NULL);
	for (int j = 0; j < jobs; j++) {
		const pid_t pid = fork();
		if (pid < 0) perror("fork"), exit(1);
		if (pid == 0) {
			work(j, jobs, arg);
			_exit(0);
		}
	}
	int bad = 0, st;
	while (wait(&st) > 0) bad |= st;
	if (bad) fprintf(stderr, "lte_search: a worker failed\n"), exit(1);
}

/* A symbol of 62 values as it is in a 1 MS/s burst; its energy. */
static float symbol(const float d[62][2], float ref[CS_PSS_LEN][2])
{
	float energy = 0;
	for (int m = 0; m < CS_PSS_LEN; m++) {
		cf s = 0;
		for (int k = 0; k < 62; k++)
			s += cs_cic(cs_tone_hz(k)) * (d[k][0] + I * d[k][1]) * (cf)cexp(I * TWO_PI * cs_tone_hz(k) * m * 1e-6);
		ref[m][0] = crealf(s), ref[m][1] = cimagf(s);
		energy += crealf(s * conjf(s));
	}
	return energy;
}

/* The place of a known sync symbol (62 values) in a 1 MS/s burst at the cell's exact frequency; its metric 0..1. */
float snap_find(const float *x, int n, const float d[62][2], int *at)
{
	float ref[CS_PSS_LEN][2], best = 0;
	const float energy = symbol(d, ref);
	for (int l = 0; l + CS_PSS_LEN <= n; l++) {
		float re = 0, im = 0, e = 1e-9f;
		for (int m = 0; m < CS_PSS_LEN; m++) {
			const float xr = x[2 * (l + m)], xi = x[2 * (l + m) + 1];
			re += xr * ref[m][0] + xi * ref[m][1];
			im += xi * ref[m][0] - xr * ref[m][1];
			e += xr * xr + xi * xi;
		}
		const float v = (re * re + im * im) / (e * energy);
		if (v > best) best = v, *at = l;
	}
	return best;
}

void snaps_load(const char *path, double fs, bool mirrored)
{
	FILE *f = fopen(path, "rb");
	if (!f) fprintf(stderr, "%s: %s\n", path, strerror(errno)), exit(1);
	if (fread(&snap_hdr, sizeof(snap_hdr), 1, f) != 1 || (memcmp(snap_hdr.magic, "P5LTE1\0", 8) && memcmp(snap_hdr.magic, "P5LTE2\0", 8)) || snap_hdr.samples < 1000 ||
	    snap_hdr.samples > 65536 || !snap_hdr.snaps || snap_hdr.snaps > 100000)
		fprintf(stderr, "%s is not a snapshot file\n", path), exit(1);
	rate = fs > 0 ? fs : snap_hdr.fs_hz;
	const size_t n = (size_t)snap_hdr.samples * snap_hdr.snaps;
	int16_t *w = malloc(n * 4);
	all = malloc(n * sizeof(cf));
	if (!w || !all) fprintf(stderr, "out of memory\n"), exit(1);
	const size_t got = fread(w, 4, n, f);
	fclose(f);
	if (got != n) fprintf(stderr, "%s is cut short\n", path), exit(1);
	if (snap_hdr.magic[5] == '2')	/* the small chip's words: 13 bits each */
		for (size_t k = 0; k < n; k++) {
			uint32_t v;
			memcpy(&v, w + 2 * k, 4);
			w[2 * k] = (int16_t)(((v >> 13 & 0x1fff) ^ 0x1000) - 0x1000);
			w[2 * k + 1] = (int16_t)(((v & 0x1fff) ^ 0x1000) - 0x1000);
		}
	for (int i = 0; i < (int)snap_hdr.snaps; i++) {
		const int16_t *q = w + 2 * (size_t)i * snap_hdr.samples;
		cf *x = all + (size_t)i * snap_hdr.samples;
		double mi = 0, mq = 0;
		for (uint32_t k = 0; k < snap_hdr.samples; k++) mi += q[2 * k], mq += q[2 * k + 1];
		mi /= snap_hdr.samples, mq /= snap_hdr.samples;
		for (uint32_t k = 0; k < snap_hdr.samples; k++)
			x[k] = (float)(q[2 * k] - mi) + (mirrored ? -I : I) * (float)(q[2 * k + 1] - mq);
	}
	free(w);
}

/* Where the burst may lie in the cell's frame of 10 ms, from its pilots (CRS): they differ from slot to slot, and every subframe
 * phones may listen to has them. The first subframe that begins in the burst, and when: the likeliest places, best first. */
void snap_subframe(const float *x, int n, int pci, int ports, struct sf_place out[most_places])
{
	enum { max = 2048, before = 1000 };
	static float sum[10][before + max];	/* of the subframe that begins there: over the ports */
	static cf part[before + max];
	if (n > max) n = max;
	memset(sum, 0, sizeof(sum));
	for (int sf = 0; sf < 10; sf++)
		for (int p = 0; p < (ports > 1 ? 2 : 1); p++) {
			memset(part, 0, sizeof(part));
			for (int s = 0; s < 2; s++)
				for (int l = 0; l < 7; l++) {
					const int first = lte_crs_first(pci, p, 2 * sf + s, l);
					if (first < 0) continue;
					float d[62][2] = {{0}}, ref[CS_PSS_LEN][2];
					cf r[12];
					lte_crs(pci, 2 * sf + s, l, r);
					for (int m = 0; m < 12; m++) {
						const int k = first + 6 * m - 5;	/* of the middle 72 tones the inner 62 */
						if (k >= 0 && k < 62) d[k][0] = crealf(r[m]), d[k][1] = cimagf(r[m]);
					}
					(void)symbol(d, ref);
					const int later = (int)(sym_us(s, l) + 0.5);
					for (int at = 0; at + CS_PSS_LEN <= n; at++) {
						const int begin = at - later + before;
						if (begin < 0) continue;
						float re = 0, im = 0;
						for (int m = 0; m < CS_PSS_LEN; m++) {
							const float xr = x[2 * (at + m)], xi = x[2 * (at + m) + 1];
							re += xr * ref[m][0] + xi * ref[m][1];
							im += xi * ref[m][0] - xr * ref[m][1];
						}
						part[begin] += re + I * im;
					}
				}
			for (int i = 0; i < before + n; i++) sum[sf][i] += crealf(part[i] * conjf(part[i]));
		}
	static float whole[10][1000];
	for (int sf = 0; sf < 10; sf++)
		for (int at = 0; at < 1000; at++) {
			whole[sf][at] = 0;
			for (int k = -1; 1000 * k + at < n; k++) whole[sf][at] += sum[(sf + k + 10) % 10][before + 1000 * k + at];
		}
	for (int i = 0; i < most_places; i++) {
		int sf = 0, at = 0;
		for (int j = 0; j < 10000; j++)
			if (whole[j / 1000][j % 1000] > whole[sf][at]) sf = j / 1000, at = j % 1000;
		out[i] = (struct sf_place){1.0 + at, sf};
		for (int j = at < 2 ? 0 : at - 2; j <= at + 2 && j < 1000; j++) whole[sf][j] = 0;	/* its flanks */
	}
}
