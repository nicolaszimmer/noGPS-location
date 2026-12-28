/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lte_fold: weak cells in many short records whose times are known.
 *   lte_fold --rate Hz records.bin times.bin                                                      is there any LTE?
 *   lte_fold [--not-mirrored] --crystal ppb --rate Hz records.bin times.bin from_khz to_khz                    which cells?
 *   ... --pci n: only this one, known from a search before; where its frames begin.
 *   times.bin: when each record began, 32-bit microseconds of the chip's clock.
 * Before both: constant tones and the wandering zero point, the receiver's own, are cut out of the spectrum.
 * First: is there any LTE? Its symbols begin with a copy of their end 1/15 ms earlier, always at the same places of the 0.5 ms slot. So each
 * record is multiplied by itself 1/15 ms later, and all records are added up by their place in the slot. The receiver's own tones
 * repeat themselves too, but at all times alike: only what comes and goes with the slot counts. The base stations' clocks are nearly
 * perfect, so the slot measured in the chip's microseconds is the error of the chip's crystal: the same at every frequency.
 * Then the sync signals, which every cell repeats every 5 ms: the matches of all records add up at their place in that period. The PSS
 * alone is no proof, disturbances reach strengths of 10 and more: a cell counts if the SSS, folded the same way, tells its number.
 * FDD with the normal cyclic prefix. One JSON line per cell, or one for the first question. */
#include <complex.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "cell_search.h"
#include "lte.h"

void cs_sss_values(int nid1, int nid2, int sf, int8_t d[62]);
#define TWO_PI 6.283185307179586
enum { period = 5000, max_points = 1000, max_out = 256 };
static float found_pss = 7.5f, found_sss = 4.5f, seen = 3.6f;	/* noise reaches 7.5 and 3.5 */
static int only = -1;		/* the known cell */

static double *when;		/* us after the first record, but for the crystal's error */

/* ---- is there LTE ---- */

enum { slot = 500, shifts = 11, places = 400 };
struct presence { double score, share, rate, slow; };
struct slots { int bins, first, width; double count_all; cf *y; };	/* y: record, lag, microsecond */

static void products_job(int job, int jobs, void *arg)
{
	const struct slots *a = arg;
	for (int i = job; i < (int)snap_hdr.snaps; i += jobs) {
		const struct snap s = snap_get(i);
		double e = 1e-9;
		for (int k = 0; k < s.n; k++) e += crealf(s.x[k] * conjf(s.x[k]));
		e /= s.n;
		for (int l = 0; l < shifts; l++) {
			cf *y = a->y + ((size_t)i * shifts + l) * places, mean = 0;
			const cf *u = s.x, *v = s.x + a->first + l;
			for (int b = 0; b < a->bins; b++) {
				float re = 0, im = 0;
				for (int k = (int)(b * s.fs * 1e-6), end = (int)((b + 1) * s.fs * 1e-6); k < end; k++) {
					re += crealf(u[k]) * crealf(v[k]) + cimagf(u[k]) * cimagf(v[k]);
					im += crealf(u[k]) * cimagf(v[k]) - cimagf(u[k]) * crealf(v[k]);
				}
				y[b] = (re + I * im) / (float)(e * a->width), mean += y[b];
			}
			/* A tone gives the same at all times */
			for (int b = 0; b < a->bins; b++) y[b] -= mean / (float)a->bins;
		}
	}
}

struct best { double score, slow; int at; cf at_lag[shifts]; double count; };
struct slopes { const struct slots *a; double from, step; int steps; struct best *out; };

/* All records added up by their place in the slot, for one length of the slot */
static void slot_fold(const struct slots *a, double slow, struct best *best)
{
	static cf sum[shifts][slot];
	static int count[slot];
	/* Where the seven copies of a slot begin, in us; each lasts 4.7 us, the first 5.2 */
	static const int starts[7] = {0, 72, 143, 215, 286, 357, 429};
	memset(sum, 0, sizeof(sum)), memset(count, 0, sizeof(count));
	const double length = slot * (1 + slow);
	for (int i = 0; i < (int)snap_hdr.snaps; i++) {
		double t = fmod(when[i], length);
		int run = 0;
		while (run < a->bins) {		/* up to the end of the slot at a time */
			const int b = (int)t < slot ? (int)t : slot - 1;
			int n = (int)ceil(length - t);
			if (n > a->bins - run) n = a->bins - run;
			if (n > slot - b) n = slot - b;
			if (n < 1) n = 1;
			for (int l = 0; l < shifts; l++) {
				const cf *y = a->y + ((size_t)i * shifts + l) * places + run;
				for (int k = 0; k < n; k++) sum[l][b + k] += y[k];
			}
			for (int k = 0; k < n; k++) count[b + k]++;
			run += n, t += n;
			if (t >= length - 0.5) t = fmax(0, t - length);
		}
	}
	for (int at = 0; at < slot; at++) {
		int c = 0;
		cf v[shifts] = {0};
		for (int m = 0; m < 7; m++)
			for (int k = 0; k < 5; k++) {
				const int b = (at + starts[m] + k) % slot;
				c += count[b];
				for (int l = 0; l < shifts; l++) v[l] += sum[l][b];
			}
		for (int l = 0; l < shifts && c; l++) {
			const double z = cabsf(v[l]) / sqrt(c);
			if (z > best->score) best->score = z, best->slow = slow, best->at = at, best->count = c, memcpy(best->at_lag, v, sizeof(v));
		}
	}
}

static void slopes_job(int job, int jobs, void *arg)
{
	const struct slopes *p = arg;
	for (int k = job; k < p->steps; k += jobs) slot_fold(p->a, p->from + k * p->step, &p->out[job]);
}

static struct best slopes(const struct slots *a, double from, double step, int steps, int jobs)
{
	struct slopes p = {.a = a, .from = from, .step = step, .steps = steps, .out = shared_memory(sizeof(struct best) * (size_t)jobs)};
	run_jobs(jobs, slopes_job, &p);
	struct best best = p.out[0];
	for (int j = 1; j < jobs; j++) if (p.out[j].score > best.score) best = p.out[j];
	return best;
}

static struct presence look(int jobs)
{
	const struct snap one = snap_get(0);
	const int records = (int)snap_hdr.snaps, lag = (int)lround(one.fs / 15e3);
	struct slots a = {.first = lag - shifts / 2, .width = (int)lround(one.fs * 1e-6)};
	a.bins = (int)((one.n - lag - shifts) / (one.fs * 1e-6));
	if (a.bins > places) a.bins = places;
	if (a.bins < 10) return (struct presence){0};
	a.y = shared_memory(sizeof(cf) * places * shifts * (size_t)records);
	run_jobs(jobs, products_job, &a);
	/* What all records have at the same place is the recording's own; what is far too loud is a disturbance */
	double power = 0;
	for (int l = 0; l < shifts; l++)
		for (int b = 0; b < a.bins; b++) {
			cf mean = 0;
			for (int i = 0; i < records; i++) mean += a.y[((size_t)i * shifts + l) * places + b];
			mean /= (float)records;
			for (int i = 0; i < records; i++) {
				cf *y = &a.y[((size_t)i * shifts + l) * places + b];
				*y -= mean, power += crealf(*y * conjf(*y));
			}
		}
	const float usual = (float)sqrt(power / ((double)records * shifts * a.bins)) + 1e-20f;
	for (int i = 0; i < records; i++)
		for (int l = 0; l < shifts; l++)
			for (int b = 0; b < a.bins; b++) {
				cf *y = &a.y[((size_t)i * shifts + l) * places + b];
				*y /= usual * fmaxf(1, cabsf(*y) / (4 * usual));
			}
	/* The crystal: up to 25 ppm. Over all records the place in the slot may wander by 2 us, then finer. */
	const double lasts = fmax(when[records - 1], 1000), step = 2 / lasts;
	const int half = (int)ceil(25e-6 / step);
	struct best b = slopes(&a, -half * step, step, 2 * half + 1, jobs);
	const double middle = b.slow;
	const struct best fine = slopes(&a, middle - 2 * step, step / 5, 21, jobs);
	if (fine.score > b.score) b = fine;
	int top = 0;
	for (int l = 0; l < shifts; l++) if (cabsf(b.at_lag[l]) > cabsf(b.at_lag[top])) top = l;
	double part = 0;
	if (top > 0 && top < shifts - 1) {
		const double y0 = cabsf(b.at_lag[top - 1]), y1 = cabsf(b.at_lag[top]), y2 = cabsf(b.at_lag[top + 1]);
		part = 0.5 * (y0 - y2) / (y0 - 2 * y1 + y2 - 1e-20);
	}
	return (struct presence){.score = b.score, .share = b.score / sqrt(b.count) * usual * 5 / 4.76, .rate = (a.first + top + part) * 15e3, .slow = b.slow};
}

/* ---- the sync signals ---- */

struct cell { int khz, pci; float pss, sss, offset; double at, p_us, frame; };	/* frame: us from the first record to a frame's start */
struct fold { int from, points, records, inverse; double crystal; struct cell *out; int *count; };

static void tones(const float *x, int n, double at, double hz, cf y[62])
{
	const int a = (int)ceil(at);
	for (int k = 0; k < 62; k++) y[k] = 0;
	for (int m = a; m < a + CS_PSS_LEN - 1 && m < n; m++) {
		const cf v = (x[2 * m] + I * x[2 * m + 1]) * (cf)cexp(-I * TWO_PI * hz * m * 1e-6);
		for (int k = 0; k < 62; k++) y[k] += v * (cf)cexp(-I * TWO_PI * cs_tone_hz(k) * (m - at) * 1e-6);
	}
	for (int k = 0; k < 62; k++) y[k] /= cs_cic(cs_tone_hz(k));
}

/* Cells of one station send their sync signals at the same moment on the same tones. The three PSS are known and a channel changes little from
 * tone to tone: so the channel of each can be told from what comes together. h: what the PSS nid2 showed; own: the channels, for all three. */
enum { near = 4, twins = 2 };
static void smoothed(const cf in[62], cf out[62])
{
	for (int k = 0; k < 62; k++) {
		cf sum = 0;
		int n = 0;
		for (int q = k - near; q <= k + near; q++) if (q >= 0 && q < 62) sum += in[q], n++;
		out[k] = sum / (float)n;
	}
}

static void separate(const cf h[62], const cf pss[3][62], int nid2, cf own[3][62])
{
	cf left[62], one[62], turn[3][62];
	memcpy(left, h, sizeof(left)), memset(own, 0, 3 * sizeof(own[0]));
	for (int r = 0; r < 3; r++) for (int k = 0; k < 62; k++) turn[r][k] = pss[r][k] * conjf(pss[nid2][k]);
	for (int round = 0; round < 4; round++)
		for (int i = 0; i < 3; i++) {
			const int r = (nid2 + i) % 3;
			for (int k = 0; k < 62; k++) left[k] += own[r][k] * turn[r][k], one[k] = left[k] * conjf(turn[r][k]);
			smoothed(one, own[r]);
			for (int k = 0; k < 62; k++) left[k] -= own[r][k] * turn[r][k];
		}
}

/* The SSS that fits best to all SSS against one PSS's channel, d: the two halves of the frame. known: only this one, id; not: any but this one. */
struct guess { int id, swap; double sss; bool ahead; };
static struct guess guess(const cf d[2][62], int nid2, int known, int not)
{
	double all = 0, best = 0, second = 0, mine = 0, other = 0;
	struct guess g = {.id = -1};
	int side = 0;
	for (int id = 0; id < 168; id++) {
		if (id == not) continue;
		int8_t s0[62], s5[62];
		cs_sss_values(id, nid2, 0, s0), cs_sss_values(id, nid2, 1, s5);
		for (int swap = 0; swap < 2; swap++) {
			cf v = 0;
			for (int k = 0; k < 62; k++) v += d[swap][k] * (float)s0[k] + d[!swap][k] * (float)s5[k];
			const double m = crealf(v * conjf(v));
			all += m;
			if (id == known) {
				if (m > mine) other = mine, mine = m, side = swap;
				else other = m;
			}
			if (m > best) second = best, best = m, g.id = id, g.swap = swap;
			else if (m > second) second = m;
		}
	}
	if (known >= 0)		/* two guesses, not 336: less will do. Its MIB has to confirm it. */
		return (struct guess){known, side, sqrt(mine / ((all - mine - other) / 334 + 1e-30)), mine > 2 * other};
	g.sss = sqrt(best / ((all - best) / 335 + 1e-30)), g.ahead = best > 1.6 * second;	/* against all the other cells' */
	return g;
}

/* Takes a cell's SSS out: what is left of it against another PSS's channel changes little from tone to tone */
static void take_out(cf d[2][62], const struct guess *g, int nid2)
{
	for (int o = 0; o < 2; o++) {
		int8_t s[62];
		cf bare[62], part[62];
		cs_sss_values(g->id, nid2, o != g->swap, s);
		for (int k = 0; k < 62; k++) bare[k] = d[o][k] * (float)s[k];
		smoothed(bare, part);
		for (int k = 0; k < 62; k++) d[o][k] -= part[k] * (float)s[k];
	}
}

/* Which cell, from the SSS. The records' own views of the channel are too noisy for that. But the channel is the same in all of them, but for
 * a turn and a fraction of a microsecond that the PSS shows (its 62 tones together are well above the noise): so all PSS give the
 * channel, and all SSS add up against it. Two sums, for the two halves of the frame, which have different SSS. Each SSS recognised is taken out
 * for the other two PSS, until nothing changes: they disturb each other alike in every record, so more records alone do not help. */
static void identify(const float *x, int width, int n, int records, const cf pss[3][62], int nid2, struct cell c[twins])
{
	enum { most = 400, steps = 24 };
	static cf yp[most][62], ys[most][62], turn[2 * steps + 1][62];
	static bool has_sss[most];
	static int half[most];
	int count = 0;
	for (int d = -steps; d <= steps; d++)
		for (int k = 0; k < 62; k++) turn[d + steps][k] = (cf)cexp(I * TWO_PI * cs_tone_hz(k) * d * 0.05e-6);
	for (int i = 0; i < records && count < most; i++) {
		const double start = fmod(when[i], c->p_us), turns = floor(when[i] / c->p_us);
		for (int wrap = 0; wrap < 2 && count < most; wrap++) {
			const double t = c->at + wrap * c->p_us - start;
			if (t < 1 || t + CS_PSS_LEN > n) continue;
			tones(x + 2 * (size_t)width * i, n, t, 0, yp[count]);
			for (int k = 0; k < 62; k++) yp[count][k] *= conjf(pss[nid2][k]);
			has_sss[count] = t >= 73;
			if (has_sss[count]) tones(x + 2 * (size_t)width * i, n, t - 2192.0 / 30.72, 0, ys[count]);
			half[count++] = ((int)turns + wrap) & 1;
		}
	}
	if (count < 6) return;
	/* The channel: begin with the record of the strongest PSS, then all, a few times */
	cf h[62], next[62], w[most], own[3][62];
	int at[most], first = 0;
	double top = 0;
	for (int i = 0; i < count; i++)
		for (int d = 0; d <= 2 * steps; d++) {
			cf v = 0;
			for (int k = 0; k < 62; k++) v += yp[i][k] * turn[d][k];
			if (cabsf(v) > top) top = cabsf(v), first = i;
		}
	memcpy(h, yp[first], sizeof(h));
	for (int again = 0; again < 8; again++) {
		separate(h, pss, nid2, own);
		memset(next, 0, sizeof(next));
		for (int i = 0; i < count; i++) {
			w[i] = 0, at[i] = steps;
			for (int d = 0; d <= 2 * steps; d++) {
				cf v = 0;
				for (int k = 0; k < 62; k++) v += yp[i][k] * turn[d][k] * conjf(own[nid2][k]);
				if (cabsf(v) > cabsf(w[i])) w[i] = v, at[i] = d;
			}
			const cf unit = conjf(w[i]) / (cabsf(w[i]) + 1e-20f);
			for (int k = 0; k < 62; k++) next[k] += yp[i][k] * turn[at[i]][k] * unit;
		}
		memcpy(h, next, sizeof(h));
	}
	cf sum[2][62] = {{0}}, d[2][62];
	for (int i = 0; i < count; i++) {
		if (!has_sss[i]) continue;
		const cf unit = conjf(w[i]) / (cabsf(w[i]) + 1e-20f);
		for (int k = 0; k < 62; k++) sum[half[i]][k] += ys[i][k] * turn[at[i]][k] * unit;
	}
	separate(h, pss, nid2, own);
	/* Up to two cells for each PSS */
	struct guess g[3 * twins];
	for (int i = 0; i < 3 * twins; i++) g[i] = (struct guess){.id = -1};
	for (int round = 0; round < 6; round++) {
		bool new = false;
		for (int i = 0; i < 3 * twins; i++) {
			const int r = (nid2 + i) % 3, one = i / 3 * 3 + r, twin = (one + 3) % 6, was = g[one].sss >= seen ? g[one].id : -1;	/* first the first of each PSS */
			if (i >= 3 && g[r].sss < seen) continue;
			for (int o = 0; o < 2; o++) for (int k = 0; k < 62; k++) d[o][k] = sum[o][k] * conjf(own[r][k]);
			for (int q = 0; q < 3 * twins; q++) if (q != one && g[q].sss >= seen) take_out(d, &g[q], q % 3);
			g[one] = guess(d, r, one == nid2 && only >= 0 ? only / 3 : -1, g[twin].sss >= seen ? g[twin].id : -1);	/* what is left of the one is not the other */
			new |= (g[one].sss >= seen ? g[one].id : -1) != was;
		}
		if (!new) break;
	}
	for (int t = 0; t < twins; t++) {
		const struct guess *a = &g[3 * t + nid2];
		if (t) c[t] = c[0], c[t].pci = -1;
		c[t].sss = (float)a->sss;
		if (a->sss < (only >= 0 && !t ? 2.5f : found_sss) || !a->ahead) continue;
		c[t].pci = 3 * a->id + nid2, c[t].frame = c->at + 1 + a->swap * c->p_us - sym_us(0, 6);
	}
}

static void fold_job(int job, int jobs, void *arg)
{
	const struct fold *a = arg;
	const int records = a->records;
	/* The slot gave the period to better than 0.1 ppm: steps of 1 us over all records */
	const double lasts = when[records - 1];
	const int slopes = 2 * (int)ceil(lasts * 0.1e-6) + 1;
	cf *mixed = malloc(sizeof(cf) * snap_hdr.samples);
	const struct snap one = snap_get(0);
	const int width = (int)(one.n / one.fs * 1e6) + 2, lags = width;
	float *x = malloc(sizeof(float) * 2 * (size_t)width * (size_t)records), *match = malloc(sizeof(float) * 3 * (size_t)lags * (size_t)records);
	static float ref[3][CS_PSS_LEN][2], sum[period + 1];
	static int seen[period + 1];
	float strength[3] = {0};
	cf pss[3][62];
	for (int r = 0; r < 3; r++)
		for (int k = 0; k < 62; k++) {
			float re, im;
			cs_pss_value(r, k, &re, &im);
			pss[r][k] = re + I * im;
		}
	for (int r = 0; r < 3; r++)
		for (int m = 0; m < CS_PSS_LEN; m++) {
			cf s = 0;
			for (int k = 0; k < 62; k++) s += cs_cic(cs_tone_hz(k)) * pss[r][k] * (cf)cexp(I * TWO_PI * cs_tone_hz(k) * m * 1e-6);
			ref[r][m][0] = crealf(s), ref[r][m][1] = cimagf(s), strength[r] += crealf(s * conjf(s));
		}
	for (int p = job; p < a->points; p += jobs) {
		const double carrier = (a->from + 100.0 * p) * 1e3, base = carrier - snap_hdr.lo_hz;
		struct cell best[3][twins] = {{{0}}};
		{
			const double off = a->crystal * carrier;
			const double fast = -(a->inverse ? -1 : 1) * off / carrier;	/* the crystal's error */
			int n = 0;
			for (int i = 0; i < records; i++) {
				const struct snap s = snap_get(i);
				float *y = x + 2 * (size_t)width * i;
				snap_mix(&s, base + off, mixed);
				n = snap_decimate(mixed, s.n, s.fs, 0, y, width);
				for (int r = 0; r < 3; r++) {
					double mean = 0, var = 1e-12;
					const int places = n - CS_PSS_LEN + 1;
					for (int l = 0; l < places; l++) {
						float re = 0, im = 0, e = 1e-9f;
						for (int m = 0; m < CS_PSS_LEN; m++) {
							const float xr = y[2 * (l + m)], xi = y[2 * (l + m) + 1];
							re += xr * ref[r][m][0] + xi * ref[r][m][1];
							im += xi * ref[r][m][0] - xr * ref[r][m][1];
							e += xr * xr + xi * xi;
						}
						const float v = (re * re + im * im) / (e * strength[r]);
						match[3 * ((size_t)i * lags + l) + r] = v;
						mean += v, var += (double)v * v;
					}
					/* Against the rest of the same record; one with a disturbance counts no more than others */
					mean /= places, var = var / places - mean * mean;
					for (int l = 0; l < places; l++) {
						float *v = &match[3 * ((size_t)i * lags + l) + r];
						*v = fminf((float)((*v - mean) / sqrt(var)), 6);
					}
				}
			}
			const int last = n - CS_PSS_LEN;
			for (int r = 0; r < 3; r++)
				for (int sl = 0; sl < slopes; sl++) {
					const double p_us = period * (1 + fast + (sl - slopes / 2) / lasts);
					memset(sum, 0, sizeof(sum)), memset(seen, 0, sizeof(seen));
					for (int i = 0; i < records; i++) {
						const double start = fmod(when[i], p_us);
						for (int l = 0; l <= last; l++) {
							double t = start + l;
							if (t >= p_us) t -= p_us;
							const int b = (int)t;
							sum[b] += match[3 * ((size_t)i * lags + l) + r], seen[b]++;
						}
					}
					for (int b = 0; b < period; b++) {
						const int c = (b + 1) % period, k = seen[b] + seen[c];
						if (k < 8) continue;
						const float z = (sum[b] + sum[c]) / sqrtf((float)k);
						if (z > best[r]->pss)
							best[r][0] = (struct cell){.khz = a->from + 100 * p, .pci = -1, .pss = z, .offset = (float)off, .at = b + 1, .p_us = p_us};
					}
				}
		}
		for (int r = 0; r < 3; r++) {
			if (best[r]->pss < found_pss || (only >= 0 && r != only % 3)) continue;
			for (int i = 0; i < records; i++) {
				const struct snap s = snap_get(i);
				snap_mix(&s, base + best[r]->offset, mixed);
				snap_decimate(mixed, s.n, s.fs, 0, x + 2 * (size_t)width * i, width);
			}
			identify(x, width, (int)(one.n / one.fs * 1e6) - 2, records, pss, r, best[r]);
		}
		for (int r = 0; r < 3; r++)
			for (int t = 0; t < twins; t++)
				if (best[r][t].pss >= found_pss && (!t || best[r][t].pci >= 0) && a->count[job] < max_out)
					a->out[job * max_out + a->count[job]++] = best[r][t];
	}
}

static int by_strength(const void *a, const void *b)
{
	const struct cell *x = a, *y = b;
	return (y->pss > x->pss) - (y->pss < x->pss);
}

int main(int argc, char **argv)
{
	bool mirrored = true, known = false;
	double crystal = 0, rate = 0;
	for (; argc > 1 && argv[1][0] == '-'; argc--, argv++) {
		if (!strcmp(argv[1], "--not-mirrored")) { mirrored = false; continue; }
		if (argc < 3) break;
		if (!strcmp(argv[1], "--crystal")) crystal = atof(argv[2]) * 1e-9, known = true;
		else if (!strcmp(argv[1], "--rate")) rate = atof(argv[2]);
		else if (!strcmp(argv[1], "--pci")) only = atoi(argv[2]), found_pss = 5.5f;
		else break;
		argc--, argv++;
	}
	if (argc != (known ? 5 : 3) || rate < 1e6)
		return fprintf(stderr, "usage: lte_fold --rate Hz records.bin times.bin\n"
			       "       lte_fold [--not-mirrored] --crystal ppb --rate Hz records.bin times.bin from_khz to_khz\n"), 2;
	snaps_load(argv[1], 0, mirrored);
	snaps_rate(rate);
	uint32_t *times = malloc(4 * (size_t)snap_hdr.snaps);
	when = malloc(sizeof(double) * (size_t)snap_hdr.snaps);
	FILE *f = fopen(argv[2], "rb");
	if (!f || fread(times, 4, snap_hdr.snaps, f) != snap_hdr.snaps) return fprintf(stderr, "%s does not fit the records\n", argv[2]), 1;
	fclose(f);
	for (uint32_t i = 0; i < snap_hdr.snaps; i++) when[i] = times[i] - times[0];
	free(times);
	const int jobs = (int)sysconf(_SC_NPROCESSORS_ONLN);
	const struct lines own = snaps_clean();
	if (!known) {
		const struct presence p = look(jobs);
		printf("{\"lte\":%.2f,\"share\":%.4f,\"rate\":%.0f,\"slow_ppb\":%.0f,\"lines\":%d,\"lines_share\":%.3f,\"cut\":%.3f,\"strongest\":[", p.score,
		       p.share, p.rate, p.slow * 1e9, own.count, own.share, own.bins / 8192.0);
		for (int l = 0; l < lines_shown && own.db[l] > 0; l++) printf("%s[%.0f,%.1f]", l ? "," : "", own.khz[l], own.db[l]);
		printf("],\"shape\":[");
		for (int b = 0; b < shape_steps; b++) printf("%s%.1f", b ? "," : "", own.shape[b]);
		return printf("]}\n"), 0;
	}
	struct fold a = {.inverse = !mirrored, .crystal = crystal, .records = (int)snap_hdr.snaps, .from = atoi(argv[3])};
	a.points = (atoi(argv[4]) - a.from) / 100 + 1;
	if (a.points < 1 || a.points > max_points) return fprintf(stderr, "lte_fold: bad range\n"), 2;
	a.out = shared_memory(sizeof(struct cell) * max_out * (size_t)jobs), a.count = shared_memory(sizeof(int) * (size_t)jobs);
	run_jobs(jobs, fold_job, &a);
	int n = 0;
	for (int j = 0; j < jobs; j++) memmove(a.out + n, a.out + j * max_out, sizeof(struct cell) * (size_t)a.count[j]), n += a.count[j];
	qsort(a.out, (size_t)n, sizeof(struct cell), by_strength);
	for (int i = 0; i < n; i++) {
		bool again = false;	/* the same cell on a neighbouring frequency */
		for (int j = 0; j < i; j++) again |= abs(a.out[i].khz - a.out[j].khz) <= 300 && (a.out[i].pci == a.out[j].pci || a.out[i].pci < 0);
		if (again) continue;
		printf("{\"khz\":%d,\"pci\":%d,\"pss\":%.1f,\"sss\":%.1f,\"offset_hz\":%.0f,\"frame_us\":%.1f}\n", a.out[i].khz, a.out[i].pci, a.out[i].pss,
		       a.out[i].sss, a.out[i].offset, a.out[i].frame);
	}
	return 0;
}
