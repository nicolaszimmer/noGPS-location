/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lte_stack: a weak cell's own messages out of many short records, taken at chosen places of its frames.
 *   lte_stack --crystal ppb --rate Hz records.bin places.bin khz pci
 *   places.bin, per record: where it begins, in us after its subframe's start (double), the frame (int32, counted from any), the
 *   subframe (int32: 0 or 5).
 * All records are laid on top of each other: the same tones, the reference signals (CRS), are in every frame. The channel is the same in all
 * records but for a turn and a fraction of a microsecond, which each record's own CRS tell; so the CRS of all records give the channel.
 * First the drift: the crystal warms up, and a millionth of a second per second moves the frames by many microseconds in the end. Where the
 * CRS of some dozen records in a row lie best shows the frames' true times; how fast these move, the carrier's true frequency.
 * MIB: it counts the frames, so it differs from one 40 ms to the next. But how it differs is known: every possible first number is
 * tried on all records together, and the whole code word, checksum included, has to fit.
 * SIB1: in the subframe 5 of every second frame, in four versions that repeat every 80 ms sample for sample. So the records themselves are
 * averaged, for each of the eight frames of 80 ms, into one clean subframe. The decoder is the Pi 5's (sib.c); the message has a checksum.
 * FDD with the normal cyclic prefix. One JSON line. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "lte.h"
#include "scan.h"

#define TWO_PI 6.283185307179586
enum { grid = 400, side = 35, before = 30, groups = 8, block = 32, steps = 222 };	/* CRS tones, every third of the 1200 of the widest cell */
static const double fine = 0.02, coarse = 11.1 / 222;	/* us; 11.1: the tones of one port, 90 kHz apart, look the same again */

struct place { double at_us; int32_t frame, sf; };
/* The CRS lie on one half of the grid for port 0 and on the other for port 1 in a slot's symbol 0, the other way round in symbol 4 */
struct rec {
	cf z[2][grid];		/* first index: symbol 0 or 4 */
	double t[2];
	int have[2];
	float delay, gain;
	cf turn;
};

static int pci, records, nfft, every = 1;	/* every: only each so-manieth block of records, to be quick */
static struct place *place;
static struct rec *rec;
static double moved, room;	/* us: to compare places, tones_job() takes only symbols that are in the record wherever within room it is moved */
static double *carrier, *late;	/* for each record: Hz off the oscillator; us the frames begin later than thought */
static cf channel[2][grid];

static double tone_hz(int k) { return 15000.0 * (k < 600 ? k - 600 : k - 599); }
static int tone_of(int g) { return pci % 3 + 3 * g; }
static double at_of(int i) { return place[i].at_us - late[i]; }

/* The record with the carrier removed, phases counted from the subframe's start */
static void baseband(int i, cf *out)
{
	const struct snap s = snap_get(i);
	const double at = at_of(i) * 1e-6, w = -TWO_PI * carrier[i];
	double e = 1e-9;
	for (int j = 0; j < s.n; j++) e += crealf(s.x[j] * conjf(s.x[j]));
	const float scale = (float)(1 / sqrt(e / s.n));
	const cf step = (cf)cexp(I * w / s.fs);
	cf p = 0;
	for (int j = 0; j < s.n; j++, p *= step) {
		if (j % 64 == 0) p = (cf)cexp(I * fmod(w * (at + j / s.fs), TWO_PI)) * scale;
		out[j] = s.x[j] * p;
	}
}

/* Where symbol sym (0..13) begins in the record, 1 us inside its cyclic prefix; -1: it is not in it */
static int symbol_at(int i, int sym)
{
	const struct snap s = snap_get(i);
	const int a = (int)ceil((sym_us(sym / 7, sym % 7) - 1 - at_of(i)) * 1e-6 * s.fs), n = (int)lround(s.fs / 15e3);
	return a < 0 || a + n > s.n ? -1 : a;
}

static cf tone(int i, const cf *x, int a, int sym, int k)
{
	const struct snap s = snap_get(i);
	const int n = (int)lround(s.fs / 15e3);
	const double w = -TWO_PI * tone_hz(k), t = (at_of(i) - sym_us(sym / 7, sym % 7)) * 1e-6 + a / s.fs;
	float pr[8], pi[8], sr[8] = {0}, si[8] = {0};
	for (int j = 0; j < 8; j++) {
		const cf p = (cf)cexp(I * w * (t + j / s.fs));
		pr[j] = crealf(p), pi[j] = cimagf(p);
	}
	const cf step = (cf)cexp(I * w * 8 / s.fs);
	const float tr = crealf(step), ti = cimagf(step), *v = (const float *)(x + a);
	for (int m = 0; m + 8 <= n; m += 8)
		for (int j = 0; j < 8; j++) {
			const float re = v[2 * (m + j)], im = v[2 * (m + j) + 1], q = pr[j];
			sr[j] += re * pr[j] - im * pi[j], si[j] += re * pi[j] + im * pr[j];
			pr[j] = q * tr - pi[j] * ti, pi[j] = q * ti + pi[j] * tr;
		}
	cf sum = 0;
	for (int j = 0; j < 8; j++) sum += sr[j] + I * si[j];
	return sum / (float)(n / 8 * 8);
}

/* CRS of port p in a symbol: 200 tones, each times what was sent there */
static void crs_of(int i, const cf *x, int a, int sf, int sym, int port, int *first, cf out[200])
{
	const int ns = 2 * sf + sym / 7, l = sym % 7;
	uint8_t c[440];
	lte_gold(1024U * (uint32_t)(7 * (ns + 1) + l + 1) * (uint32_t)(2 * pci + 1) + (uint32_t)(2 * pci + 1), c, 440);
	*first = lte_crs_first(pci, port, ns, l);
	for (int m = 0; m < 200; m++) {
		const cf r = ((1 - 2 * c[2 * (10 + m)]) + I * (1 - 2 * c[2 * (10 + m) + 1])) * (float)M_SQRT1_2;
		out[m] = tone(i, x, a, sym, *first + 6 * m) * conjf(r);
	}
}

static bool roomy(int i, int a)
{
	const struct snap s = snap_get(i);
	const double from = a - moved * 1e-6 * s.fs, more = room * 1e-6 * s.fs;
	return from - more >= 0 && from + more + s.fs / 15e3 <= s.n;
}

static void tones_job(int job, int jobs, void *arg)
{
	(void)arg;
	cf *x = malloc(sizeof(cf) * snap_hdr.samples), v[200];
	for (int i = job; i < records; i += jobs) {
		struct rec *r = &rec[i];
		if (i / block % every) continue;
		memset(r, 0, sizeof(*r));
		baseband(i, x);
		for (int sym = 0; sym < 14; sym++) {
			const int l = sym % 7, a = l == 0 || l == 4 ? symbol_at(i, sym) : -1, type = l == 4;
			if (a < 0 || (room > 0 && !roomy(i, a))) continue;
			for (int port = 0; port < 2; port++) {
				int first;
				crs_of(i, x, a, place[i].sf, sym, port, &first, v);
				for (int m = 0; m < 200; m++) r->z[type][(first + 6 * m - tone_of(0)) / 3] += v[m];
			}
			r->t[type] += sym_us(sym / 7, l), r->have[type]++;
		}
		for (int type = 0; type < 2; type++)
			if (r->have[type] > 1) {
				r->t[type] /= r->have[type];
				for (int g = 0; g < grid; g++) r->z[type][g] /= (float)r->have[type];
			}
	}
}

static int port_of(int type, int g) { return (lte_crs_first(pci, 0, 0, 4 * type) - tone_of(0)) / 3 != g % 2; }

struct work { double middle, step; int half; bool blind; };

/* Each record's own delay and turn: against the channel known so far, or blind, as if it had one path */
static void align_job(int job, int jobs, void *arg)
{
	const struct work *w = arg;
	const int n = 2 * w->half + 1;
	cf *e = malloc(sizeof(cf) * (size_t)n * grid);
	for (int d = 0; d < n; d++)
		for (int g = 0; g < grid; g++) e[d * grid + g] = (cf)cexp(I * TWO_PI * tone_hz(tone_of(g)) * (w->middle + (d - w->half) * w->step) * 1e-6);
	for (int i = job; i < records; i += jobs) {
		struct rec *r = &rec[i];
		float top = -1;
		for (int d = 0; d < n; d++) {
			cf v[2] = {0};
			for (int type = 0; type < 2; type++) {
				if (!r->have[type]) continue;
				const int odd = port_of(type, 0);
				for (int g = 0; g < grid; g++) {
					const cf q = r->z[type][g] * e[d * grid + g];
					v[w->blind ? (g + odd) % 2 : 0] += w->blind ? q : q * conjf(channel[type][g]);
				}
			}
			const float p = crealf(v[0] * conjf(v[0])) + crealf(v[1] * conjf(v[1]));
			if (p > top) top = p, r->delay = (float)(w->middle + (d - w->half) * w->step), r->turn = conjf(v[0]) / (cabsf(v[0]) + 1e-20f), r->gain = sqrtf(p);
		}
	}
	free(e);
}

/* How well the CRS of each block of records fit for each delay */
static void profile_job(int job, int jobs, void *arg)
{
	float (*out)[steps] = arg;
	cf (*e)[grid] = malloc(sizeof(cf[grid]) * steps);
	for (int d = 0; d < steps; d++) for (int g = 0; g < grid; g++) e[d][g] = (cf)cexp(I * TWO_PI * tone_hz(tone_of(g)) * (d - steps / 2) * coarse * 1e-6);
	for (int b = job; b * block < records; b += jobs)
		for (int i = b % every ? records : b * block; i < records && i < (b + 1) * block; i++)
			for (int type = 0; type < 2; type++) {
				if (!rec[i].have[type]) continue;
				for (int d = 0; d < steps; d++) {
					cf v[2] = {0};
					for (int g = 0; g < grid; g += 2) v[0] += rec[i].z[type][g] * e[d][g], v[1] += rec[i].z[type][g + 1] * e[d][g + 1];
					out[b][d] += crealf(v[0] * conjf(v[0])) + crealf(v[1] * conjf(v[1]));
				}
			}
	free(e);
}

static double time_of(int i) { return place[i].frame * 0.01; }

/* All that was received on the CRS' tones. From place to place there are more or fewer symbols in the records: what a place is worth is the
 * share of this that it explains. */
static double energy(void)
{
	double e = 1e-30;
	for (int i = 0; i < records; i++)
		for (int type = 0; type < 2; type++)
			if (rec[i].have[type]) for (int g = 0; g < grid; g++) e += crealf(rec[i].z[type][g] * conjf(rec[i].z[type][g]));
	return e;
}

/* How late the frames are, but for multiples of 11.1 us, which the CRS do not tell: only where the symbols are looked for in the right place
 * do they have their full strength. Looks reach times step around. */
static void place_all(int jobs, int reach, double step)
{
	const int blocks = (records + block - 1) / block;
	double top = 0, best = 0, now = 0;
	float (*fit)[steps] = shared_memory(sizeof(float[steps]) * (size_t)blocks);
	for (int k = -reach; k <= reach; k++) {
		for (int i = 0; i < records; i++) late[i] += k * step - now;
		now = k * step;
		memset(fit, 0, sizeof(float[steps]) * (size_t)blocks);
		run_jobs(jobs, tones_job, NULL);
		run_jobs(jobs, profile_job, fit);
		double sum = 0;
		for (int b = 0; b < blocks; b += every) {
			float m = 0;
			for (int d = 0; d < steps; d++) m = fmaxf(m, fit[b][d]);
			sum += m;
		}
		sum /= energy();
		if (sum > top) top = sum, best = now;
	}
	for (int i = 0; i < records; i++) late[i] += best - now;
}

/* The frames' lateness over time: the path through all blocks that fits best, not faster than 2 us per block; smoothed by straight
 * lines over some blocks, whose slope corrects the carrier. Returns how far it went, us. */
static double follow(int jobs, double hz)
{
	enum { jump = 40 };
	const int blocks = (records + block - 1) / block;
	float (*fit)[steps] = shared_memory(sizeof(float[steps]) * (size_t)blocks);
	run_jobs(jobs, profile_job, fit);
	int (*from)[steps] = malloc(sizeof(int[steps]) * (size_t)blocks);
	double *path = malloc(sizeof(double) * (size_t)blocks), *when = malloc(sizeof(double) * (size_t)blocks), sum[2][steps];
	for (int b = 0; b < blocks; b++) {
		int n = 0;
		when[b] = 0;
		for (int i = b * block; i < records && i < (b + 1) * block; i++) when[b] += time_of(i), n++;
		when[b] /= n;
		for (int d = 0; d < steps; d++) {
			int best = d;
			if (b) for (int q = -jump; q <= jump; q++) if (sum[(b - 1) % 2][(d + q + steps) % steps] > sum[(b - 1) % 2][best]) best = (d + q + steps) % steps;
			from[b][d] = best;
			sum[b % 2][d] = fit[b][d] + (b ? sum[(b - 1) % 2][best] : 0);
		}
	}
	int at = 0;
	for (int d = 1; d < steps; d++) if (sum[(blocks - 1) % 2][d] > sum[(blocks - 1) % 2][at]) at = d;
	path[blocks - 1] = 0;
	for (int b = blocks - 1; b > 0; b--) {	/* on beyond the 11.1 us */
		const int was = from[b][at], step = (was - at + steps + steps / 2) % steps - steps / 2;
		path[b - 1] = path[b] + step * coarse, at = was;
	}
	for (int b = blocks - 1; b >= 0; b--) path[b] += (at - steps / 2) * coarse - path[0];
	double least = 1e9, most = -1e9;
	for (int i = 0; i < records; i++) {
		const double t = time_of(i);
		double w = 0, x = 0, y = 0, xx = 0, xy = 0;
		for (int b = 0; b < blocks; b++) {	/* a line through the blocks around, the nearest counting most */
			const double dt = when[b] - t, g = exp(-dt * dt / (2 * 1.5 * 1.5));
			w += g, x += g * dt, y += g * path[b], xx += g * dt * dt, xy += g * dt * path[b];
		}
		const double det = w * xx - x * x, slope = det > 1e-3 * w * w ? (w * xy - x * y) / det : 0, here = (y - slope * x) / w;
		late[i] += here;
		carrier[i] -= slope * 1e-6 * hz;	/* a clock that runs faster comes with an oscillator that is higher */
		least = fmin(least, here), most = fmax(most, here);
	}
	free(from), free(path), free(when);
	return most - least;
}

/* The channel: the mean of all records, turned and shifted; then smoothed over +-reach of the same port's tones */
static void add_up(int reach)
{
	static cf sum[2][grid];
	int n[2] = {0};
	memset(sum, 0, sizeof(sum));
	for (int i = 0; i < records; i++) {
		cf e[grid];
		for (int g = 0; g < grid; g++) e[g] = (cf)cexp(I * TWO_PI * tone_hz(tone_of(g)) * rec[i].delay * 1e-6) * rec[i].turn;
		for (int type = 0; type < 2; type++) {
			if (!rec[i].have[type]) continue;
			n[type]++;
			for (int g = 0; g < grid; g++) sum[type][g] += rec[i].z[type][g] * e[g];
		}
	}
	for (int type = 0; type < 2; type++)
		for (int g = 0; g < grid; g++) {
			cf v = 0;
			int c = 0;
			for (int q = -reach; q <= reach; q++) if (g + 2 * q >= 0 && g + 2 * q < grid) v += sum[type][g + 2 * q], c++;
			channel[type][g] = n[type] ? v / (float)(c * n[type]) : 0;
		}
}

/* All records on top of each other */
static void settle(int jobs)
{
	run_jobs(jobs, tones_job, NULL);
	struct work w = {.step = fine, .half = 2 * side, .blind = true};
	run_jobs(jobs, align_job, &w);
	add_up(3);
	w.blind = false, w.half = side;
	for (int again = 0; again < 7; again++) run_jobs(jobs, align_job, &w), add_up(again < 2 ? 3 : again < 4 ? 1 : 0);
}

/* The carrier's offset turns symbol 4 against symbol 0, one way where it comes after it (286 us), the other where before (214 us). Right is the
 * offset with which one smooth channel per port fits both symbols of all records. */
struct offsets { cf (*tones)[2][grid]; double from, step; int count; float *fit; };

static void offset_job(int job, int jobs, void *arg)
{
	enum { reach = 4 };
	const struct offsets *o = arg;
	cf *turn = malloc(sizeof(cf) * (size_t)records);
	int port[2][grid];
	for (int type = 0; type < 2; type++) for (int g = 0; g < grid; g++) port[type][g] = port_of(type, g);
	float strong[2] = {0};
	for (int i = 0; i < records; i++)
		for (int type = 0; type < 2; type++) {
			cf sum[2] = {0};
			for (int g = 0; g < grid; g++) sum[port[type][g]] += o->tones[i][type][g];
			for (int q = 0; q < 2; q++) strong[q] += crealf(sum[q] * conjf(sum[q]));
		}
	const int first_port = strong[1] > strong[0];
	for (int k = job; k < o->count; k += jobs) {
		static cf ref[2][grid];
		float fit = 0, power[2] = {1, 1};	/* of ref */
		for (int again = 0; again < 5; again++) {	/* first: as if there were one path */
			cf sum[2][grid] = {{0}}, smooth[2][grid];
			int n[2] = {0};
			fit = 0;
			for (int i = 0; i < records; i++) {
				cf v = 0, by[2];
				for (int type = 0; type < 2; type++) {
					by[type] = (cf)cexp(-I * TWO_PI * (o->from + k * o->step) * rec[i].t[type] * 1e-6);
					if (!rec[i].have[type]) continue;
					const cf *z = o->tones[i][type];
					cf q = 0;
					if (again) for (int g = 0; g < grid; g++) q += z[g] * conjf(ref[type][g]);
					else for (int g = 0; g < grid; g++) if (port[type][g] == first_port) q += z[g];
					v += q * by[type];
				}
				fit += crealf(v * conjf(v)) / (power[0] * (float)(rec[i].have[0] > 0) + power[1] * (float)(rec[i].have[1] > 0) + 1e-30f);
				turn[i] = conjf(v) / (cabsf(v) + 1e-20f);
				for (int type = 0; type < 2; type++) {
					if (!rec[i].have[type]) continue;
					const cf *z = o->tones[i][type], u = turn[i] * by[type];
					for (int g = 0; g < grid; g++) sum[type][g] += z[g] * u;
					n[type]++;
				}
			}
			/* A port has every second tone of the grid in one symbol, the others in the other: together all of them */
			for (int p = 0; p < 2; p++)
				for (int g = 0; g < grid; g++) {
					cf v = 0;
					for (int q = -reach; q <= reach; q++) {
						const int at = g + q;
						if (at < 0 || at >= grid) continue;
						const int type = port[0][at] == p ? 0 : 1;
						if (n[type]) v += sum[type][at] / (float)n[type] * (float)(reach + 1 - abs(q));
					}
					smooth[p][g] = v;
				}
			for (int type = 0; type < 2; type++) {
				power[type] = 0;
				for (int g = 0; g < grid; g++) ref[type][g] = smooth[port[type][g]][g], power[type] += crealf(ref[type][g] * conjf(ref[type][g]));
			}
		}
		o->fit[k] = fit;
	}
	free(turn);
}

/* Each record's delay by its own CRS, each port and symbol for itself: that works with any offset */
static void delay_job(int job, int jobs, void *arg)
{
	struct offsets *o = arg;
	for (int i = job; i < records; i += jobs) {
		float top = -1;
		for (int d = -2 * side; d <= 2 * side; d++) {
			cf v[2][2] = {{0}}, e = (cf)cexp(I * TWO_PI * tone_hz(tone_of(0)) * d * fine * 1e-6);
			const cf step = (cf)cexp(I * TWO_PI * 45e3 * d * fine * 1e-6);
			for (int g = 0; g < grid; g++, e *= step) for (int type = 0; type < 2; type++) v[type][g % 2] += rec[i].z[type][g] * e;
			float p = 0;
			for (int type = 0; type < 2; type++) for (int q = 0; q < 2; q++) p += crealf(v[type][q] * conjf(v[type][q]));
			if (p > top) top = p, rec[i].delay = (float)(d * fine);
		}
		for (int type = 0; type < 2; type++)
			for (int g = 0; g < grid; g++) o->tones[i][type][g] = rec[i].z[type][g] * (cf)cexp(I * TWO_PI * tone_hz(tone_of(g)) * rec[i].delay * 1e-6);
	}
}

/* The best offset of those from middle - half * step on, and how well it fits */
static float best_offset(int jobs, struct offsets *o, double middle, double step, int half, double *off)
{
	o->from = middle - half * step, o->step = step, o->count = 2 * half + 1;
	run_jobs(jobs, offset_job, o);
	int best = 0;
	for (int k = 1; k < o->count; k++) if (o->fit[k] > o->fit[best]) best = k;
	*off = o->from + best * step;
	return o->fit[best];
}

static void move(double us, double hz)
{
	for (int i = 0; i < records; i++) late[i] += us, carrier[i] += hz;
}

/* The carrier's offset, and once more the frames' place among those that the CRS do not tell apart: together, as a wrong one of the two blurs
 * the other. Most records have only the shorter way between the symbols, so the fit repeats every 4667 Hz; but the CRS are strongest where the
 * tones do not run into each other. Leaves everything on top of each other. */
static double tune(int jobs)
{
	enum { shifts = 1, bases = 1 };
	const double shift = 11.111, base = 14000 / 3.;
	struct offsets o = {.tones = shared_memory(sizeof(cf[2][grid]) * (size_t)records), .fit = shared_memory(sizeof(float) * 64)};
	double at_us = 0, at_hz = 0, us = 0, hz = 0;
	float top = -1;
	room = shifts * shift + 0.1;
	for (int k = -shifts; k <= shifts; k++)
		for (int b = -bases; b <= bases; b++) {
			move(k * shift - at_us, b * base - at_hz);
			at_us = moved = k * shift, at_hz = b * base;
			run_jobs(jobs, tones_job, NULL);
			run_jobs(jobs, delay_job, &o);
			double off;
			const float fit = best_offset(jobs, &o, 0, 250, 10, &off);
			if (fit > top) top = fit, us = at_us, hz = at_hz + off;
		}
	move(us - at_us, hz - at_hz);
	room = moved = 0;
	run_jobs(jobs, tones_job, NULL);
	run_jobs(jobs, delay_job, &o);
	double off;
	best_offset(jobs, &o, 0, 25, 14, &off);
	move(0, off);
	settle(jobs);
	return hz + off;
}

/* A port's channel at any of the 1200 tones */
static cf port_channel(int port, int k)
{
	cf sum = 0;
	float w = 0;
	for (int type = 0; type < 2; type++)
		for (int g = (k - tone_of(0)) / 3 - 4; g <= (k - tone_of(0)) / 3 + 4; g++) {
			if (g < 0 || g >= grid || port_of(type, g) != port) continue;
			const float q = 10 - fabsf((float)(tone_of(g) - k));
			if (q > 0) sum += q * channel[type][g], w += q;
		}
	return w > 0 ? sum / w : 0;
}

/* ---- MIB ---- */

struct soft { int frame; float bit[3][480]; };		/* sent from 1, 2 or 4 ports */
struct found { double score, second; int first, ports; unsigned rest; };	/* rest: the message without the number */

static int mib_records(struct soft *all, int max)
{
	uint8_t rk[240], rl[240];
	lte_pbch_res(pci, rk, rl);
	cf *x = malloc(sizeof(cf) * snap_hdr.samples), h[4][72], (*y)[240] = malloc(sizeof(cf[240]) * (size_t)max), pilots[2][12] = {{0}};
	int n = 0, first[2] = {0};
	for (int i = 0; i < records && n < max; i++) {
		if (place[i].sf != 0) continue;
		int a[4], in = 0;
		for (int l = 0; l < 4; l++) in += (a[l] = symbol_at(i, 7 + l)) >= 0;
		if (in < 4) continue;
		baseband(i, x);
		cf e[72];
		for (int k = 0; k < 72; k++) e[k] = (cf)cexp(I * TWO_PI * tone_hz(564 + k) * rec[i].delay * 1e-6) * rec[i].turn;
		for (int m = 0; m < 240; m++) y[n][m] = tone(i, x, a[rl[m]], 7 + rl[m], 564 + rk[m]) * e[rk[m]];
		for (int p = 0; p < 2; p++) {
			cf r[12];
			first[p] = lte_crs_first(pci, 2 + p, 1, 1);
			lte_crs(pci, 1, 1, r);
			for (int m = 0; m < 12; m++) pilots[p][m] += tone(i, x, a[1], 8, 564 + first[p] + 6 * m) * conjf(r[m]) * e[first[p] + 6 * m];
		}
		all[n++].frame = place[i].frame;
	}
	for (int k = 0; k < 72; k++) {
		h[0][k] = port_channel(0, 564 + k), h[1][k] = port_channel(1, 564 + k);
		for (int p = 0; p < 2; p++) {
			cf sum = 0;
			float w = 0;
			for (int m = 0; m < 12; m++) {
				const float q = 12 - fabsf((float)(first[p] + 6 * m - k));
				if (q > 0) sum += q * pilots[p][m], w += q;
			}
			h[2 + p][k] = n ? sum / (w * (float)n) : 0;
		}
	}
	for (int i = 0; i < n; i++)
		for (int t = 0; t < 3; t++)
			for (int m = 0; m < 240; m += 2) {
				const cf r0 = y[i][m], r1 = y[i][m + 1];
				cf x0, x1;
				if (t == 0) x0 = conjf(h[0][rk[m]]) * r0, x1 = conjf(h[0][rk[m + 1]]) * r1;
				else {
					const int p = t == 2 ? m / 2 % 2 : 0, q = t == 2 ? p + 2 : 1;
					const cf ha = (h[p][rk[m]] + h[p][rk[m + 1]]) * 0.5f, hb = (h[q][rk[m]] + h[q][rk[m + 1]]) * 0.5f;
					x0 = conjf(ha) * r0 + hb * conjf(r1), x1 = conjf(ha) * r1 - hb * conjf(r0);
				}
				float *b = &all[i].bit[t][2 * m];
				b[0] = crealf(x0), b[1] = cimagf(x0), b[2] = crealf(x1), b[3] = cimagf(x1);
			}
	free(x), free(y);
	return n;
}

struct mib_work { const struct soft *all; int n; struct found *out; };

/* The code is linear: the word of a message is that of its frame number times that of the rest. So for each number the first frame may
 * have, its part is taken away and all frames add up to one word: the rest, which stays the same. It is decoded like any MIB. What the
 * standard calls spare may be anything; newer networks use it. Right is what has a right checksum and no frame number left. */
static void mib_job(int job, int jobs, void *arg)
{
	static const int ports[3] = {1, 2, 4};
	const struct mib_work *w = arg;
	struct found *best = &w->out[job];
	uint8_t (*number)[1920] = malloc(256 * 1920), none[1920], word[1920], st[120], ix[120], bits[40];
	lte_conv_order(40, st, ix);
	for (int t = 0; t < 3; t++) {
		double power = 1e-20;
		for (int i = 0; i < w->n; i++) for (int j = 0; j < 480; j++) power += (double)w->all[i].bit[t][j] * w->all[i].bit[t][j];
		lte_pbch_encode(0, ports[t], pci, none);
		for (unsigned v = 0; v < 256; v++) lte_pbch_encode(v << 10, ports[t], pci, number[v]);
		for (int first = job; first < 1024; first += jobs) {
			float sum[1920] = {0}, soft[3][40] = {{0}};
			for (int i = 0; i < w->n; i++) {
				const int sfn = (first + w->all[i].frame) & 1023, part = 480 * (sfn % 4);
				const uint8_t *e = number[sfn / 4] + part;
				const float *b = w->all[i].bit[t];
				for (int j = 0; j < 480; j++) sum[part + j] += e[j] ? -b[j] : b[j];
			}
			for (int j = 0; j < 1920; j++) soft[st[j % 120]][ix[j % 120]] += sum[j];
			const float *const streams[3] = {soft[0], soft[1], soft[2]};
			lte_conv_decode(streams, 40, bits);
			unsigned rest = 0, crc = 0;
			for (int k = 0; k < 24; k++) rest = rest << 1 | bits[k];
			for (int k = 24; k < 40; k++) crc = crc << 1 | bits[k];
			if (crc != lte_crc(bits, 24, 0x1021, 16) || rest >> 10 & 255 || rest >> 21 > 5) continue;
			lte_pbch_encode(rest, ports[t], pci, word);
			double fit = 0;
			for (int j = 0; j < 1920; j++) fit += word[j] ^ none[j] ? -sum[j] : sum[j];
			fit /= sqrt(power);
			if (fit > best->score) *best = (struct found){.score = fit, .second = best->score, .first = first, .ports = ports[t], .rest = rest};
			else if (fit > best->second) best->second = fit;
		}
	}
	free(number);
}

static struct found mib(const struct soft *all, int n, int jobs)
{
	struct mib_work w = {.all = all, .n = n, .out = shared_memory(sizeof(struct found) * (size_t)jobs)};
	run_jobs(jobs, mib_job, &w);
	struct found b = {0};
	for (int j = 0; j < jobs; j++) {
		const struct found f = w.out[j];
		if (f.score > b.score) b.second = fmax(b.score, f.second), b.score = f.score, b.first = f.first, b.ports = f.ports, b.rest = f.rest;
		else b.second = fmax(b.second, f.score);
	}
	return b;
}

/* ---- SIB1 ---- */

/* The mean of all records of subframe 5, by the frame's place in 80 ms */
static void stack(cf *out[groups], int n, int count[groups])
{
	const double fs = snap_get(0).fs;
	float *weight[groups];
	cf *x = malloc(sizeof(cf) * snap_hdr.samples);
	for (int g = 0; g < groups; g++) weight[g] = calloc((size_t)n, sizeof(float)), memset(out[g], 0, sizeof(cf) * (size_t)n), count[g] = 0;
	for (int i = 0; i < records; i++) {
		if (place[i].sf != 5) continue;
		const int g = place[i].frame & (groups - 1);
		const double from = (-before + rec[i].delay - at_of(i)) * 1e-6 * fs, whole = floor(from), part = from - whole;
		baseband(i, x);
		lte_fft(x, nfft, -1);
		for (int k = 0; k < nfft; k++) x[k] *= (cf)cexp(I * TWO_PI * (k < nfft / 2 ? k : k - nfft) * part / nfft) / (float)nfft * rec[i].turn;
		lte_fft(x, nfft, 1);
		for (int k = 24; k < nfft - 24; k++) {	/* its edges are blurred */
			const int to = k - (int)whole;
			if (to >= 0 && to < n) out[g][to] += x[k], weight[g][to] += 1;
		}
		count[g]++;
	}
	for (int g = 0; g < groups; g++) {
		for (int k = 0; k < n; k++) if (weight[g][k] > 0) out[g][k] /= weight[g][k];
		free(weight[g]);
	}
	free(x);
}

int main(int argc, char **argv)
{
	double crystal = 0, rate = 0;
	for (; argc > 2 && argv[1][0] == '-'; argc -= 2, argv += 2) {
		if (!strcmp(argv[1], "--crystal")) crystal = atof(argv[2]) * 1e-9;
		else if (!strcmp(argv[1], "--rate")) rate = atof(argv[2]);
		else break;
	}
	if (argc != 5 || rate < 1e6) return fprintf(stderr, "usage: lte_stack --crystal ppb --rate Hz records.bin places.bin khz pci\n"), 2;
	const int khz = atoi(argv[3]), jobs = (int)sysconf(_SC_NPROCESSORS_ONLN);
	pci = atoi(argv[4]);
	if (khz <= 0 || pci < 0 || pci > 503) return fprintf(stderr, "lte_stack: no such cell\n"), 2;
	snaps_load(argv[1], 0, true);
	snaps_rate(rate);
	records = (int)snap_hdr.snaps;
	for (nfft = 1; 2 * nfft <= (int)snap_hdr.samples;) nfft *= 2;
	place = malloc(sizeof(*place) * (size_t)records);
	FILE *f = fopen(argv[2], "rb");
	if (!f || fread(place, sizeof(*place), (size_t)records, f) != (size_t)records) return fprintf(stderr, "%s does not fit the records\n", argv[2]), 1;
	fclose(f);
	snaps_clean();
	rec = shared_memory(sizeof(*rec) * (size_t)records);
	carrier = malloc(sizeof(double) * (size_t)records), late = calloc((size_t)records, sizeof(double));
	for (int i = 0; i < records; i++) carrier[i] = khz * 1e3 * (1 + crystal) - snap_hdr.lo_hz;

	/* A computer that calculates in between heats the crystal: the frames may be hundreds of us from where they were expected */
	every = records / block / 12 + 1;
	place_all(jobs, 14, 22.2);
	every = 1;
	double drift = 0;
	for (int again = 0; again < 3; again++) {
		run_jobs(jobs, tones_job, NULL);
		const double went = follow(jobs, khz * 1e3);
		if (!again) drift = went;
		if (again == 1) place_all(jobs, 1, 11.1);
	}
	const double off = tune(jobs);
	double signal = 0, power = 0;
	int tones = 0, n = 0;
	for (int type = 0; type < 2; type++) for (int g = 0; g < grid; g++) signal += crealf(channel[type][g] * conjf(channel[type][g])) / (2 * grid);
	for (int i = 0; i < records; i++)
		for (int type = 0; type < 2; type++)
			if (rec[i].have[type]) for (int g = 0; g < grid; g++) power += crealf(rec[i].z[type][g] * conjf(rec[i].z[type][g])), tones++;
	if (!tones) return printf("{\"records\":%d,\"late_us\":0,\"drift_us\":0,\"offset_hz\":0,\"crs_db\":-99,\"mib_records\":0,\"mib_score\":0,\"mib_second\":0}\n", records), 0;	/* none where it should be */
	power /= tones;
	signal = fmax(signal - power * 2 * grid / tones, 1e-9 * power);

	struct soft *all = malloc(sizeof(*all) * (size_t)records);
	n = mib_records(all, records);
	const struct found m = mib(all, n, jobs);
	/* 3072 guesses, of which chance passes the checksum and the empty number once in 5000 times, and then fits badly */
	const bool sure = m.score > 7 && m.score > 1.3 * m.second;
	static const int widths[6] = {6, 15, 25, 50, 75, 100};
	printf("{\"records\":%d,\"late_us\":%.2f,\"drift_us\":%.1f,\"offset_hz\":%.0f,\"crs_db\":%.1f,\"mib_records\":%d,\"mib_score\":%.1f,\"mib_second\":%.1f", records, late[0], drift, off,
	       10 * log10(signal / (power - signal)), n, m.score, m.second);
	if (sure) {
		const struct sib_cell c = {.pci = pci, .nprb = widths[m.rest >> 21], .ports = m.ports, .phich_ext = m.rest >> 20 & 1, .phich_res = m.rest >> 18 & 3};
		printf(",\"prb\":%d,\"ports\":%d,\"phich\":%u,\"spare\":%u,\"first_frame\":%d", c.nprb, c.ports, m.rest >> 18 & 7, m.rest & 1023, m.first);
		const int len = (int)ceil((1000 + 2 * before) * 1e-6 * rate);
		cf *sum[groups];
		int count[groups];
		for (int g = 0; g < groups; g++) sum[g] = malloc(sizeof(cf) * (size_t)len);
		stack(sum, len, count);
		struct sib_soft *soft = calloc(1, sizeof(*soft));
		struct sib_trace trace = {.snr_db = -99};
		struct sib1_info info;
		uint8_t msg[280];
		int tried = 0;
		bool read = false;
		float left = 0;
		for (int version = 0; version < 4 && !read; version++) {
			const int g = (2 * version - m.first) & (groups - 1);	/* frames 0, 2, 4, 6 of 80 ms */
			const struct snap s = {.x = sum[g], .n = len, .fs = rate};
			if (!count[g]) continue;
			tried++;
			left += lte_sib_left(&s, before, &c);
			const int bytes = lte_sib(&s, before, 5, 0, &c, soft, &trace, msg);
			read = bytes > 0 && sib1_cell(msg, bytes, &info) == 0;
		}
		printf(",\"sib_records\":%d,\"sib_db\":%.1f,\"control\":%d,\"control_size\":%.2f,\"tried\":%d,\"sib_left\":%.2f", count[0] + count[1] + count[2] + count[3] + count[4] + count[5] + count[6] + count[7],
		       trace.snr_db, trace.dci, trace.pcfich, tried, tried ? left / (float)tried : 0);
		if (read) {
			printf(",\"plmn\":[");
			for (int i = 0; i < info.nplmn; i++) printf("%s\"%03d-%0*d\"", i ? "," : "", info.plmn[i].mcc, info.plmn[i].mnc_digits, info.plmn[i].mnc);
			printf("],\"tac\":%u,\"cell_id\":%u,\"sib_band\":%d,\"barred\":%s", info.tac, info.cell_id, info.band, info.barred ? "true" : "false");
		}
	}
	printf("}\n");
	return 0;
}
