/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* lte_search: LTE cells in a file of short snapshots taken around one frequency. Cell search (PSS, SSS) by NoModem's
 * pss.c and sss.c; here: the front end that brings any sample rate to their 1 MS/s, the vote over the snapshots, the
 * MIB. One JSON line per cell on stdout, progress on stderr. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "cell_search.h"
#include "lte.h"

void cs_sss_values(int nid1, int nid2, int sf, int8_t d[62]);

#define TWO_PI 6.283185307179586
enum { max_hits = 4000, max_cells = 64, max_dec = 1024 };

struct hit {
	int khz, pci, layout, sf, sure, snap;
	float sss, pss, cfo_hz, power;
};

struct cell {
	int khz, pci, layout, sure, weak, tried;
	float cfo_hz, sss, power, pss;
	bool has_mib;
	struct mib mib;
};

struct search {
	int from, to, step, shifts, points, snaps;
	double ppb;		/* the crystal's error, once known: cells sit there */
	struct hit *hits;	/* max_hits per job */
	int *count;
};

/* Records much shorter than the 1024 us that pss_search() takes at once share it. Between them noise as strong as they are: next
 * to silence a few samples would look like anything. */
enum { slot_us = 256, whole_us = 1024 };

static int fill(const struct snap *s, double hz, double shift_us, cf *mixed, float *x, bool shared)
{
	static uint32_t seed = 1;
	snap_mix(s, hz, mixed);
	const int n = snap_decimate(mixed, s->n, s->fs, shift_us, x, shared ? slot_us : max_dec);
	if (!shared) return n;
	double e = 0;
	for (int k = 0; k < 2 * n; k++) e += x[k] * x[k];
	const float amp = (float)sqrt(3 * e / (2 * n + 1));	/* of an even distribution as strong */
	for (int k = 2 * n; k < 2 * slot_us; k++) seed = seed * 1664525u + 1013904223u, x[k] = amp * ((float)(seed >> 8) / 8388608.0f - 1);
	return n;
}

static void search_job(int job, int jobs, void *arg)
{
	const struct search *a = arg;
	float *mem = aligned_alloc(16, sizeof(float) * 2 * CS_PSS_FLOATS);
	cf *mixed = malloc(sizeof(cf) * snap_hdr.samples);
	static float x0[2 * max_dec], x1[2 * max_dec];
	pss_init(mem, mem + CS_PSS_FLOATS);
	struct hit *out = a->hits + job * max_hits;
	const struct snap first = snap_get(0);
	const bool shared = first.n / first.fs * 1e6 < slot_us - 4;
	const int together = shared ? whole_us / slot_us : 1;
	for (int p = job; p < a->points; p += jobs) {
		const int khz = a->from + p * a->step;
		const double centre = khz * 1e3 * a->ppb * 1e-9, hz = khz * 1e3 + centre - snap_hdr.lo_hz;
		bool active = false;	/* a sync signal here: then the snapshots past a->snaps, too */
		for (int i = 0; i + together <= (int)snap_hdr.snaps && (i < a->snaps || active); i += together) {
			int n0 = 0, n1 = 0, used = 0;
			for (int k = 0; k < together; k++) {
				const struct snap s = snap_get(i + k);
				used = fill(&s, hz, 0, mixed, x0 + 2 * k * slot_us, shared);
			}
			n0 = shared ? whole_us : used;
			struct pss_hit h;
			pss_search(x0, n0, a->shifts, &h);
			for (int r = 0; r < 3; r++) {
				if (h.cand[r][0].metric < CS_PSS_MIN) continue;
				active = true;
				if (!n1) {
					for (int k = 0; k < together; k++) {
						const struct snap s = snap_get(i + k);
						used = fill(&s, hz, 0.5, mixed, x1 + 2 * k * slot_us, shared);
					}
					n1 = shared ? whole_us : used;
				}
				struct cs_ident id;
				const int sure = cs_identify(x0, n0, x1, n1, h.cand[r], &id);
				if (!sure || fabsf(id.pss.cfo_hz) > a->step * 500.0f) continue;
				if (shared && id.pss.pos % slot_us + CS_PSS_LEN > used) continue;	/* across the end of a record */
				const float *x = id.half ? x1 : x0;
				float e = 0;
				for (int m = 0; m < 2 * CS_PSS_LEN; m++) e += x[2 * id.pss.pos + m] * x[2 * id.pss.pos + m];
				if (a->count[job] == max_hits) return;
				out[a->count[job]++] = (struct hit){
					.khz = khz, .pci = id.pci, .layout = id.sss.layout, .sf = id.sss.sf, .sure = sure == 2,
					.snap = i + (shared ? id.pss.pos / slot_us : 0), .sss = id.sss.metric, .pss = id.pss.metric,
					.cfo_hz = id.pss.cfo_hz + (float)centre, .power = id.pss.metric * e / CS_PSS_LEN};
			}
		}
	}
}

/* The hits of one cell (PCI, frame layout, within 300 kHz) into one entry, at the raster point its offset is smallest. */
static int group(const struct hit *h, int n, double ppb, struct cell *c)
{
	int cells = 0;
	for (int i = 0; i < n; i++) {
		int j = 0;
		while (j < cells && !(c[j].pci == h[i].pci && c[j].layout == h[i].layout && abs(c[j].khz - h[i].khz) <= 300)) j++;
		if (j == cells) {
			if (cells == max_cells) continue;
			c[cells++] = (struct cell){.khz = h[i].khz, .pci = h[i].pci, .layout = h[i].layout};
		}
	}
	int kept = 0;
	for (int j = 0; j < cells; j++) {
		int best_khz = 0, best_n = 0;
		float best_off = 0;
		for (int khz = c[j].khz - 300; khz <= c[j].khz + 300; khz += 100) {
			int k = 0;
			float off = 0;
			for (int i = 0; i < n; i++)
				if (h[i].khz == khz && h[i].pci == c[j].pci && h[i].layout == c[j].layout)
					k += h[i].sure ? 4 : 1, off += (h[i].sure ? 4.0f : 1.0f) * fabsf(h[i].cfo_hz - (float)(khz * ppb * 1e-6));
			if (k && (!best_n || k > 2 * best_n || (2 * k > best_n && off / (float)k < best_off)))
				best_khz = khz, best_n = k, best_off = off / (float)k;
		}
		struct cell r = {.khz = best_khz, .pci = c[j].pci, .layout = c[j].layout};
		float w = 0;
		for (int i = 0; i < n; i++)
			if (h[i].khz == best_khz && h[i].pci == r.pci && h[i].layout == r.layout) {
				h[i].sure ? r.sure++ : r.weak++;
				r.cfo_hz += h[i].sss * h[i].cfo_hz, w += h[i].sss;
				r.power += h[i].power, r.pss += h[i].pss;
				r.sss = fmaxf(r.sss, h[i].sss);
			}
		r.cfo_hz /= w, r.power /= (float)(r.sure + r.weak), r.pss /= (float)(r.sure + r.weak);
		c[kept++] = r;
	}
	return kept;
}

struct mibs {
	struct cell *cells;	/* shared: each cell's result is written by one job */
	int n;
};

static void mib_job(int job, int jobs, void *arg)
{
	const struct mibs *a = arg;
	cf *mixed = malloc(sizeof(cf) * snap_hdr.samples);
	static float x[2 * max_dec];
	for (int j = job; j < a->n; j += jobs) {
		struct cell *c = &a->cells[j];
		if (c->layout == CS_FDD_EXT || c->layout == CS_TDD_EXT) continue;
		/* FDD: the PSS, just before the PBCH. TDD: subframe 0's SSS, just after it. */
		const bool tdd = c->layout == CS_TDD_NORMAL;
		float d[62][2] = {{0}};
		int8_t sss[62];
		cs_sss_values(c->pci / 3, c->pci % 3, 0, sss);
		for (int k = 0; k < 62; k++) {
			if (tdd) d[k][0] = sss[k];
			else cs_pss_value(c->pci % 3, k, &d[k][0], &d[k][1]);
		}
		const double f = c->khz * 1e3 + c->cfo_hz - snap_hdr.lo_hz;
		const double sync_us = tdd ? sym_us(1, 6) : sym_us(0, 6);
		for (int i = 0; i < (int)snap_hdr.snaps && !c->has_mib; i++) {
			const struct snap s = snap_get(i);
			int at = 0;
			snap_mix(&s, f, mixed);
			if (snap_find(x, snap_decimate(mixed, s.n, s.fs, 0, x, max_dec), d, &at) < 0.15f) continue;
			c->tried++;
			c->has_mib = lte_mib(&s, 1.0 + at - sync_us, f, c->pci, &c->mib);
		}
	}
}

static int by_khz(const void *a, const void *b)
{
	const struct cell *x = a, *y = b;
	return x->khz != y->khz ? x->khz - y->khz : x->pci - y->pci;
}

int main(int argc, char **argv)
{
	int jobs = (int)sysconf(_SC_NPROCESSORS_ONLN), from = 0, to = 0, shifts = 0, snaps = 0;
	double fs_forced = 0, ppb = 0;
	bool ppb_known = false, mirrored = true;	/* the chip's spectrum is: x = I - jQ */
	const char *path = NULL;
	for (int i = 1; i < argc; i++) {
		const bool more = i + 1 < argc;
		if (!strcmp(argv[i], "--jobs") && more) jobs = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--from") && more) from = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--to") && more) to = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--fs") && more) fs_forced = atof(argv[++i]);
		else if (!strcmp(argv[i], "--ppb") && more) ppb = atof(argv[++i]), ppb_known = true;
		else if (!strcmp(argv[i], "--search") && more) snaps = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--not-mirrored")) mirrored = false;
		else if (argv[i][0] != '-' && !path) path = argv[i];
		else goto usage;
	}
	if (!path) {
usage:
		fprintf(stderr, "usage: lte_search [--from kHz --to kHz] [--fs Hz] [--ppb crystal error] [--search n] [--not-mirrored]\n"
				"                  [--jobs n] file\n"
				"  --search n: look everywhere in the first n snapshots, in the rest only where these had a sync signal\n");
		return 2;
	}
	snaps_load(path, fs_forced, mirrored);
	const double fs = snap_get(0).fs;
	if (jobs < 1) jobs = 1;
	if (jobs > 16) jobs = 16;
	const int lo_khz = (int)lround(snap_hdr.lo_hz / 1e3), reach = (int)(fs / 2e3) - 600;
	if (!from) from = lo_khz - 8000;
	if (!to) to = lo_khz + 8000;
	if (from < lo_khz - reach) from = lo_khz - reach;
	if (to > lo_khz + reach) to = lo_khz + reach;
	from = (from + 99) / 100 * 100;	/* the LTE raster */
	shifts = ppb_known ? 3 : CS_SHIFTS_WIDE;

	struct search a = {.from = from, .to = to, .step = 100, .shifts = shifts, .ppb = ppb,
			   .snaps = snaps > 0 && snaps < (int)snap_hdr.snaps ? snaps : (int)snap_hdr.snaps,
			   .points = to >= from ? (to - from) / 100 + 1 : 0};
	a.hits = shared_memory(sizeof(struct hit) * max_hits * (size_t)jobs);
	a.count = shared_memory(sizeof(int) * (size_t)jobs);
	run_jobs(jobs, search_job, &a);
	int n = 0;
	for (int j = 0; j < jobs; j++) { /* close the gaps between the jobs' lists */
		memmove(a.hits + n, a.hits + j * max_hits, sizeof(struct hit) * (size_t)a.count[j]);
		n += a.count[j];
	}
	struct cell *cells = shared_memory(sizeof(struct cell) * max_cells);
	int nc = group(a.hits, n, ppb, cells);
	run_jobs(jobs, mib_job, &(struct mibs){cells, nc});

	/* A cell: seen for sure twice, or its MIB's CRC agrees. Single sightings are reported as such on stderr only. */
	qsort(cells, (size_t)nc, sizeof(*cells), by_khz);
	int shown = 0, single = 0;
	for (int i = 0; i < nc; i++) {
		const struct cell *c = &cells[i];
		if (!c->has_mib && c->sure < 2) {
			single += c->sure;
			continue;
		}
		shown++;
		const float m = fminf(c->pss, 0.999f);
		printf("{\"khz\":%d,\"pci\":%d,\"duplex\":\"%s\",\"cp\":\"%s\",\"signal_db\":%.1f,\"snr_db\":%.1f,\"offset_hz\":%.0f,"
		       "\"seen\":%d,\"weak\":%d", c->khz, c->pci, c->layout >= CS_TDD_NORMAL ? "TDD" : "FDD",
		       c->layout % 2 ? "extended" : "normal", 10 * log10f(c->power + 1e-9f), 10 * log10f(m / (1 - m)),
		       c->cfo_hz, c->sure, c->weak);
		if (c->has_mib)
			printf(",\"prb\":%d,\"ports\":%d,\"sfn\":%d,\"mib_agree\":%.2f,\"phich\":[%d,%d]", c->mib.nprb, c->mib.ports,
			       c->mib.sfn, c->mib.agree, c->mib.phich_res, c->mib.phich_ext);
		printf("}\n");
	}
	fprintf(stderr, "lte_search: %u snapshots of %.0f us at %.3f MS/s, %d frequencies: %d cells, %d single sightings\n",
		snap_hdr.snaps, snap_hdr.samples / fs * 1e6, fs / 1e6, a.points, shown, single);
	return 0;
}
