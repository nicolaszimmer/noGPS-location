/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lte_sib1: operator, area code and cell identity of known cells, from long snapshots taken on their frequency.
 *   lte_sib1 [--fs Hz] file cell...   cell: khz:offset_hz:pci:fdd|tdd:prb:ports:phich_res:phich_ext
 * One JSON line per cell on stdout, a line per cell about the attempts on stderr. Without SIB1 the first has "clear": how many recordings of
 * its place were good enough, but had none. With it, it also has the cell's
 * timetable of the other system information, and "frames": [snapshot, where a frame begins in it (us), its number] from the MIBs.
 *   lte_sib1 [--fs Hz] --window subframe:ms file cell ms...
 * One of those messages, from snapshots taken in its windows. Each window begins in that subframe of a frame and has that many
 * ms; one ms per snapshot says how long after the window's begin it should have started. What the message says of other cells. */
#include <complex.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "cell_search.h"
#include "lte.h"
#include "scan.h"

void cs_sss_values(int nid1, int nid2, int sf, int8_t d[62]);
enum { max_cells = 32, max_dec = 4096, most_frames = 64, most_shots = 1024 };

struct job {
	int khz;
	double offset;
	struct sib_cell cell;
	struct sib_trace trace;
	struct sib1_info info;
	bool found;
	int synced;
	int clear;	/* subframes 5 heard well, but without a message to all: every second one should have SIB1 */
	double rate;	/* the true sample rate / the one given */
	int nframes;
	struct { int snap, number; double us; } frames[most_frames];
};

/* --window: one message, one cell */
struct window {
	int first, ms;
	double started[most_shots];
	struct job job;
	struct si_info info;
	struct { bool known; int at, whole, control; double us, sure; } shot[most_shots];	/* at: the subframe of the window */
};

/* Where the subframe with this sync symbol (0 or 5) starts in the snapshot, us; false: it is not there. */
static bool locate(const struct snap *s, const struct job *a, double f, const float d[62][2], cf *mixed, float *x, double *t0)
{
	int at = 0;
	snap_mix(s, f, mixed);
	if (snap_find(x, snap_decimate(mixed, s->n, s->fs, 0, x, max_dec), d, &at) < 0.15f) return false;
	*t0 = 1.0 + at - (a->cell.tdd ? sym_us(1, 6) : sym_us(0, 5));
	return true;
}

/* The offset the search gives is some hundred Hz off, and the crystal drifts when the chip starts anew. Nor is the chip's
 * sample rate known to the 0.001 % a wide cell needs. Each symbol begins with a copy of its end, 1/15 ms earlier. The turn
 * between the two, over all snapshots, gives the offset (up to +-7.5 kHz; lte_sib itself follows +-1 kHz). Taken in bands
 * 990 kHz apart over the cell's width, it changes evenly from band to band if the rate is wrong (up to +-0.7 %). */
static void refine(struct job *a, double *f, const float d[62][2], cf *mixed, float *x)
{
	static float later[2 * max_dec];
	const double useful = 1e3 / 15, step = 990e3;
	const int side = (int)((a->cell.nprb * 0.09 - 0.5) / 0.99), n = 2 * side + 1;	/* bands */
	double _Complex turn[21] = {0};
	double noise = 0;
	for (int i = 0; i < (int)snap_hdr.snaps; i++) {
		struct snap s = snap_get(i);
		double t0;
		s.fs *= a->rate;
		if (!locate(&s, a, *f, d, mixed, x, &t0)) continue;
		for (int b = 0; b < n; b++) {
			snap_mix(&s, *f + (b - side) * step, mixed);
			snap_decimate(mixed, s.n, s.fs, 0, x, max_dec);
			const int len = snap_decimate(mixed, s.n, s.fs, useful, later, max_dec);
			for (int sl = a->cell.tdd ? 0 : -4; sl < (a->cell.tdd ? 2 : 6); sl++)	/* TDD: phones may send in the others */
				for (int l = 0; l < 7; l++) {
					const int end = (int)floor(t0 + sym_us(sl, l) - 1.0);
					for (int k = end - 4; k <= end; k++) {
						if (k < 0 || k >= len) continue;
						const cf p = x[2 * k] + I * x[2 * k + 1], q = later[2 * k] + I * later[2 * k + 1];
						turn[b] += conjf(p) * q;
						noise += crealf(p * conjf(p)) * crealf(q * conjf(q));
					}
				}
		}
	}
	if (noise == 0) return;
	noise /= 2 * n;		/* variance of a band's sum, real or imaginary part */
	/* The turn per band under which all bands agree best */
	double best = 0, at = 0, even = 0;
	double _Complex sum = 0;
	for (int g = n > 1 ? -3000 : 0; g <= (n > 1 ? 3000 : 0); g++) {
		double _Complex v = 0;
		for (int b = 0; b < n; b++) v += turn[b] * cexp(-I * g * 1e-3 * (b - side));
		if (g == 0) even = cabs(v);
		if (cabs(v) > best) best = cabs(v), at = g * 1e-3, sum = v;
	}
	/* Only if that is clearly better than the rate given (log likelihood ratio) */
	if ((best - even) * best / n / noise < 12) {
		at = 0, sum = 0;
		for (int b = 0; b < n; b++) sum += turn[b];
	}
	const double turns_us = 2 * M_PI * useful * 1e-6;
	*f += carg(sum) / turns_us;
	a->rate *= 1 - at / (turns_us * step);
}

static void work(int job, int jobs, void *arg)
{
	struct job *all = arg;
	cf *mixed = malloc(sizeof(cf) * snap_hdr.samples);
	struct sib_soft *soft = malloc(sizeof(*soft));
	static float x[2 * max_dec];
	for (int j = job; j < max_cells && all[j].khz; j += jobs) {
		struct job *a = &all[j];
		float d[62][2] = {{0}};
		int8_t sss[62];
		cs_sss_values(a->cell.pci / 3, a->cell.pci % 3, 1, sss);	/* the SSS of subframe 5 */
		for (int k = 0; k < 62; k++) d[k][0] = sss[k];
		double f = a->khz * 1e3 + a->offset - snap_hdr.lo_hz;
		a->rate = 1;
		for (int again = 0; again < 2; again++) refine(a, &f, d, mixed, x);
		memset(soft, 0, sizeof(*soft));
		for (int i = 0; i < (int)snap_hdr.snaps && !a->found; i++) {
			struct snap s = snap_get(i);
			double t0;
			s.fs *= a->rate;
			if (!locate(&s, a, f, d, mixed, x, &t0)) continue;
			if (t0 < -3 || t0 + 1000 > s.n / s.fs * 1e6) continue;	/* not all of it inside */
			a->synced++;
			uint8_t msg[280];
			struct sib_trace one = {.snr_db = -99};
			const int len = lte_sib(&s, t0, 5, f, &a->cell, soft, &one, msg);
			a->trace.tried += one.tried, a->trace.dci += one.dci;
			if (one.combined) a->trace.combined = one.combined;
			a->trace.snr_db = fmaxf(a->trace.snr_db, one.snr_db), a->trace.pcfich = fmaxf(a->trace.pcfich, one.pcfich);
			a->clear += !one.dci && one.snr_db >= 5;
			a->found = len > 0 && sib1_cell(msg, len, &a->info) == 0;	/* else: other system information */
		}
		if (a->found && a->info.nsi) {	/* the frames' numbers, to know when the messages of the timetable come */
			cs_sss_values(a->cell.pci / 3, a->cell.pci % 3, 0, sss);
			for (int k = 0; k < 62; k++) d[k][0] = sss[k];
			for (int i = 0; i < (int)snap_hdr.snaps && a->nframes < most_frames; i++) {
				struct snap s = snap_get(i);
				struct mib m;
				double t0;
				s.fs *= a->rate;
				if (!locate(&s, a, f, d, mixed, x, &t0) || !lte_mib(&s, t0, f, a->cell.pci, &m)) continue;
				a->frames[a->nframes].snap = i, a->frames[a->nframes].number = m.sfn, a->frames[a->nframes++].us = t0;
			}
		}
		a->offset = f + snap_hdr.lo_hz - a->khz * 1e3;
	}
}

/* Which subframes each snapshot holds, from the cell's pilots; what they say. */
static void look(int job, int jobs, void *arg)
{
	struct window *w = arg;
	struct job *a = &w->job;
	cf *mixed = malloc(sizeof(cf) * snap_hdr.samples);
	static float x[2 * max_dec];
	const double f = a->khz * 1e3 + a->offset - snap_hdr.lo_hz;
	for (int i = job; i < (int)snap_hdr.snaps; i += jobs) {
		const struct snap s = snap_get(i);
		struct sf_place place[most_places];
		int sf = 0;
		double t0 = 0;
		snap_mix(&s, f, mixed);
		snap_subframe(x, snap_decimate(mixed, s.n, s.fs, 0, x, max_dec), a->cell.pci, a->cell.ports, place);
		for (int k = 0; k < most_places; k++) {
			const float v = lte_pilots(&s, place[k].t0_us, place[k].subframe, f, &a->cell);
			if (v > w->shot[i].sure) w->shot[i].sure = v, t0 = place[k].t0_us, sf = place[k].subframe;
		}
		/* By chance: 1 / sqrt(pairs of pilots), three times that once in 700 snapshots; with something else on the air a little more.
		 * A cell 3 dB below the noise has 0.27. Nothing to hear is not rare: with TDD it may have been the phones' turn. */
		w->shot[i].known = w->shot[i].sure > fmaxf(0.12f, 3 / sqrtf(8.0f * a->cell.nprb * (a->cell.ports > 1 ? 2 : 1)));
		if (!w->shot[i].known) continue;
		/* The frame has ten, the expected time says which ten */
		const double expected = w->started[i] + t0 * 1e-3;
		w->shot[i].at = sf - w->first + 10 * (int)floor((expected - (sf - w->first)) / 10 + 0.5);
		w->shot[i].us = t0;
	}
}

static void read_window(struct window *w)
{
	struct job *a = &w->job;
	struct sib_soft *soft = calloc(1, sizeof(*soft));
	const double f = a->khz * 1e3 + a->offset - snap_hdr.lo_hz;
	for (int i = 0; i < (int)snap_hdr.snaps && !a->found; i++) {
		const struct snap s = snap_get(i);
		for (int k = 0; k < 2 && !a->found; k++) {
			const int at = w->shot[i].at + k, before = a->trace.dci;
			const double t0 = w->shot[i].us + 1000 * k;
			if (!w->shot[i].known || at < 0 || at >= w->ms || t0 + 1000 > s.n / s.fs * 1e6) continue;
			uint8_t msg[280];
			a->synced++;
			w->shot[i].whole |= 1 << k;
			const int len = lte_sib(&s, t0, (w->first + at) % 10, f, &a->cell, soft, &a->trace, msg);
			a->found = len > 0 && si_read(msg, len, &w->info) == 0;
			if (a->trace.dci > before) w->shot[i].control |= 1 << k;
		}
	}
}

static void print_blocks(uint64_t sibs)
{
	const char *comma = "";
	printf("[");
	for (int n = 2; n < 64; n++)
		if (sibs >> n & 1) printf("%s%d", comma, n), comma = ",";
	printf("]");
}

static void print_cells(const struct named_cells *c)
{
	printf("[");
	for (int i = 0; i < c->n; i++) printf("%s%d", i ? "," : "", c->pci[i]);
	printf("]");
}

static int one_window(struct window *w)
{
	const int cores = (int)sysconf(_SC_NPROCESSORS_ONLN);
	struct job *a = &w->job;
	run_jobs(cores, look, w);
	read_window(w);
	fprintf(stderr, "lte_sib1: PCI %d: %d subframes of the window in %u snapshots, %d with a control message, SNR %.1f dB: %s\n",
		a->cell.pci, a->synced, snap_hdr.snaps, a->trace.dci, a->trace.snr_db, !a->found ? "no message" : a->trace.combined ? "read from several" : "read");
	/* whole: the window's subframes that were recorded from begin to end, control: those with a message to all phones */
	printf("{\"khz\":%d,\"pci\":%d,\"whole\":[", a->khz, a->cell.pci);
	const char *comma = "";
	for (int i = 0; i < (int)snap_hdr.snaps; i++)
		for (int k = 0; k < 2; k++)
			if (w->shot[i].whole >> k & 1) printf("%s%d", comma, w->shot[i].at + k), comma = ",";
	printf("],\"control\":["), comma = "";
	for (int i = 0; i < (int)snap_hdr.snaps; i++)
		for (int k = 0; k < 2; k++)
			if (w->shot[i].control >> k & 1) printf("%s%d", comma, w->shot[i].at + k), comma = ",";
	printf("],\"late_ms\":[");
	for (int i = 0; i < (int)snap_hdr.snaps; i++) {	/* against the time that was expected; null: the cell was not heard */
		if (w->shot[i].known) printf("%s%.3f", i ? "," : "", w->shot[i].at - (w->started[i] + w->shot[i].us * 1e-3));
		else printf("%snull", i ? "," : "");
	}
	printf("]");
	if (a->found) {
		printf(",\"sibs\":"), print_blocks(w->info.sibs);
		printf(",\"own\":"), print_cells(&w->info.own);
		printf(",\"carriers\":[");
		for (int i = 0; i < w->info.ncarriers; i++) {
			printf("%s{\"earfcn\":%d,\"prb\":%d,\"priority\":%d,\"cells\":", i ? "," : "", w->info.carrier[i].earfcn, w->info.carrier[i].prb,
			       w->info.carrier[i].priority);
			print_cells(&w->info.carrier[i].cells);
			printf("}");
		}
		printf("]");
	}
	printf("}\n");
	return 0;
}

int main(int argc, char **argv)
{
	double fs = 0;
	const char *path = NULL;
	struct job *all = shared_memory(sizeof(*all) * (max_cells + 1));
	struct window *w = shared_memory(sizeof(*w));
	int n = 0, shots = 0;
	for (int i = 1; i < argc; i++) {
		char duplex[4];
		struct job a = {0};
		int ext;
		if (!strcmp(argv[i], "--fs") && i + 1 < argc) fs = atof(argv[++i]);
		else if (!strcmp(argv[i], "--window") && i + 1 < argc && sscanf(argv[i + 1], "%d:%d", &w->first, &w->ms) == 2) i++;
		else if (!path) path = argv[i];
		else if (w->ms && n && shots < most_shots) w->started[shots++] = atof(argv[i]);
		else if (n < max_cells && sscanf(argv[i], "%d:%lf:%d:%3[^:]:%d:%d:%d:%d", &a.khz, &a.offset, &a.cell.pci, duplex, &a.cell.nprb,
						 &a.cell.ports, &a.cell.phich_res, &ext) == 8 && a.khz > 0 && a.cell.pci >= 0 && a.cell.pci < 504 &&
			 a.cell.nprb >= 6 && a.cell.nprb <= 100 && (a.cell.ports == 1 || a.cell.ports == 2 || a.cell.ports == 4) &&
			 a.cell.phich_res >= 0 && a.cell.phich_res < 4) {
			a.cell.phich_ext = ext, a.cell.tdd = duplex[0] == 't';
			a.trace.snr_db = -99;
			all[n++] = a;
		} else {
			fprintf(stderr, "lte_sib1: '%s' is not a cell\n", argv[i]);
			return 2;
		}
	}
	if (!n) return fprintf(stderr, "usage: lte_sib1 [--fs Hz] file khz:offset_hz:pci:fdd|tdd:prb:ports:phich_res:phich_ext...\n"), 2;
	snaps_load(path, fs, true);
	if (w->ms) {
		if (n != 1 || shots != (int)snap_hdr.snaps) return fprintf(stderr, "lte_sib1: --window takes one cell and a time per snapshot\n"), 2;
		w->job = all[0];
		return one_window(w);
	}
	const int cores = (int)sysconf(_SC_NPROCESSORS_ONLN);
	run_jobs(n < cores ? n : cores, work, all);
	for (int j = 0; j < n; j++) {
		const struct job *a = &all[j];
		fprintf(stderr, "lte_sib1: PCI %d: %d subframes in %u snapshots, %d with a control message, control size %.2f, SNR %.1f dB, offset %+.0f Hz, sample rate %+.4f %%: %s\n",
			a->cell.pci, a->synced, snap_hdr.snaps, a->trace.dci, a->trace.pcfich, a->trace.snr_db, a->offset, (a->rate - 1) * 100,
			!a->found ? "no SIB1" : a->trace.combined ? "SIB1 from several" : "SIB1");
		if (!a->found) {
			if (a->clear) printf("{\"khz\":%d,\"pci\":%d,\"clear\":%d}\n", a->khz, a->cell.pci, a->clear);
			continue;
		}
		printf("{\"khz\":%d,\"pci\":%d,\"plmn\":[", a->khz, a->cell.pci);
		for (int i = 0; i < a->info.nplmn; i++)
			printf("%s\"%03d-%0*d\"", i ? "," : "", a->info.plmn[i].mcc, a->info.plmn[i].mnc_digits, a->info.plmn[i].mnc);
		printf("],\"tac\":%u,\"cell_id\":%u,\"sib_band\":%d,\"barred\":%s", a->info.tac, a->info.cell_id, a->info.band,
		       a->info.barred ? "true" : "false");
		if (a->info.nsi) {
			printf(",\"window_ms\":%d,\"messages\":[", a->info.window);
			for (int i = 0; i < a->info.nsi; i++) {
				printf("%s{\"frames\":%d,\"sibs\":", i ? "," : "", a->info.si[i].period);
				print_blocks(a->info.si[i].sibs);
				printf("}");
			}
			printf("],\"uplink\":%d,\"true_offset_hz\":%.1f,\"rate\":%.8f,\"frames\":[", a->info.tdd ? a->info.uplink : -1, a->offset, a->rate);
			for (int i = 0; i < a->nframes; i++)
				printf("%s[%d,%.1f,%d]", i ? "," : "", a->frames[i].snap, a->frames[i].us, a->frames[i].number);
			printf("]");
		}
		printf("}\n");
	}
	return 0;
}
