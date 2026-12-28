/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "round.h"

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "radio.h"
#include "scan.h"

enum { most = 32, tries = 3, band_from = 2620900, band_step = 500, band_steps = 137, raster = 100, at_a_time = 5 };
#define PERIOD 5000.0		/* us: the PSS come back */
#define A_HINT 7.5f		/* a glance's PSS that is worth a closer look; disturbances of a strong carrier reach 7 */

/* A cell heard before. Networks keep their time, so how long after another one's its PSS comes stays the same for hours. Cells whose times are known
 * against each other are a set. */
struct known {
	int khz, pci, set, missed;	/* missed: so many times in a row it was looked for and not found */
	int rounds;			/* so many it was heard in */
	double after_us;		/* of its set's zero, 0 to 5000 */
	float level_db, snr_db;
	uint16_t history;		/* a bit for each time it was looked for, the last one lowest */
	bool clear;			/* heard so well once that this is proof enough */
	bool marked;			/* round_mark */
	bool found, looked, tried;	/* in this round: tried is a short search at any time, which weak cells do not show in */
};
static struct known known[most];
static int cells, rounds, sets, step, next_carrier, new;
static bool whole_turn;
enum { most_wanted = 16 };
static struct { int khz, round; } vain[most_wanted];	/* carriers that somebody wanted, when they were searched */
static int owed_ms;			/* one piece of discovery may take longer than its time; the next rounds make up for it */
static float dull[band_steps];		/* a hint there that was no cell */
static double cold;			/* the crystal when the chip has just been switched on */
static bool cold_known, elsewhere;
static struct round_cell result[most];
static int results;

/* What tells the time in this round: the last cell found */
static struct base { bool valid; int set, starts; uint32_t at_us, jumped; float part_us; double after_us; } base;

void round_forget(void)
{
	cells = rounds = sets = step = next_carrier = 0, cold_known = false, whole_turn = false;
	memset(dull, 0, sizeof(dull)), memset(vain, 0, sizeof(vain)), owed_ms = 0;
}

int round_result(const struct round_cell **c) { *c = result; return results; }
bool round_moved(void) { return elsewhere; }
int round_band(void) { return 1000 * step / band_steps; }
bool round_remembers(void) { return cells > 0; }
void round_unmark(void) { for (struct known *c = known; c < known + cells; c++) c->marked = false; }
void round_mark(int khz, int pci) { for (struct known *c = known; c < known + cells; c++) if (c->khz == khz && c->pci == pci) c->marked = true; }

static int times(uint16_t bits) { int n = 0; for (; bits; bits &= (uint16_t)(bits - 1)) n++; return n; }
static bool timed(void) { return base.valid && base.starts == scan_starts; }
static double within(double us) { us = fmod(us, PERIOD); return us < 0 ? us + PERIOD : us; }
static double between(double a, double b) { const double d = within(a - b); return d > PERIOD / 2 ? PERIOD - d : d; }
static uint32_t base_us(void) { return base.at_us + (scan_jumped() - base.jumped); }
static uint32_t expected(const struct known *c) { return base_us() + (uint32_t)llround(within(c->after_us - base.after_us) * (1 + scan_crystal())); }

/* A free place, or that of the cell which has not been found for the longest; first those heard only once */
static struct known *room(void)
{
	if (cells < most) return &known[cells++];
	struct known *worst = NULL;
	for (struct known *c = known; c < known + most; c++) if (!c->found && (!worst || c->missed + 1000 * (c->rounds < 2) > worst->missed + 1000 * (worst->rounds < 2))) worst = c;
	return worst;
}

/* What a search has found goes into the memory. Returns how many of them were in it before this round. */
static int learn(void)
{
	int old = 0;
	for (int k = 0; k < scan_many; k++) {
		const struct scan_cell *f = &scan_found[k];
		struct known *c = NULL;
		for (int j = 0; j < cells; j++) if (known[j].khz == f->khz && known[j].pci == f->pci) c = &known[j];
		if (!timed()) base = (struct base){true, c ? c->set : ++sets, scan_starts, f->at_us, scan_jumped(), f->part_us, c ? c->after_us : 0};
		const double after = within(base.after_us + ((double)(int32_t)(f->at_us - base_us()) + (double)(f->part_us - base.part_us)) / (1 + scan_crystal()));
		if (c && c->set != base.set) {		/* now both sets are known against each other */
			const double on = c->after_us - after;
			const int gone = base.set;
			for (int j = 0; j < cells; j++) if (known[j].set == gone) known[j].set = c->set, known[j].after_us = within(known[j].after_us + on);
			base = (struct base){true, c->set, scan_starts, f->at_us, scan_jumped(), f->part_us, c->after_us};
		} else base.at_us = f->at_us, base.part_us = f->part_us, base.jumped = scan_jumped(), base.after_us = after;
		if (c) old += c->history != 0;		/* not only since this round */
		else if ((c = room())) *c = (struct known){.khz = f->khz, .pci = f->pci}, new++;
		else continue;
		c->set = base.set, c->after_us = base.after_us, c->level_db = f->level_db, c->snr_db = f->snr_db, c->clear |= f->sss >= 7, c->found = c->looked = true;
	}
	return old;
}

/* The cell most likely to be there now: found the last time, often found, strong. marked: only of those */
static struct known *likely(bool marked)
{
	struct known *best = NULL;
	float top = -1;
	for (struct known *c = known; c < known + cells; c++) {
		const float z = 10000.0f * !c->missed + 1000 * (float)times(c->history & 0xff) + c->level_db;
		if (!c->tried && c->history && (c->marked || !marked) && z > top) top = z, best = c;
	}
	return best;
}

/* Is a cell found that sends at the same time on the same carrier? */
static bool heard_with(const struct known *c)
{
	for (int j = 0; j < cells; j++) if (known[j].found && known[j].khz == c->khz && known[j].set == c->set && between(known[j].after_us, c->after_us) < 100) return true;
	return false;
}

/* The carriers of all known cells, each once. Returns how many. */
static int carriers(int khz[most])
{
	int n = 0;
	for (int j = 0; j < cells; j++) {
		bool again = false;
		for (int k = 0; k < n; k++) again |= khz[k] == known[j].khz;
		if (!again) khz[n++] = known[j].khz;
	}
	return n;
}

/* A PSS shows up to 0.3 MHz beside its carrier, a little weaker. So glances every 0.5 MHz are enough, and only a hint is worth all carriers around. */
static const char *discover(void)
{
	const int khz = band_from + step * band_step;
	const int here = step;
	const char *e;
	float score;
	uint32_t at;
	step = (step + 1) % band_steps;
	for (int j = 0; j < cells; j++) if (known[j].khz - khz < 700 && khz - known[j].khz < 700) return NULL;	/* that carrier has its own turn */
	if ((e = scan_glance(khz, 160, &score, &at))) return strcmp(e, "out of reach") ? e : NULL;
	if (score < A_HINT || score < 1.3f * dull[here]) return NULL;
	for (int k = 1; k <= at_a_time; k++) {		/* 0, -1, 1, -2, 2 */
		const int near = khz + (k & 1 ? k / 2 : -k / 2) * raster;
		if ((e = scan_near(near, at, 64))) return e;
		if (scan_many) return learn(), dull[here] = 0, NULL;
	}
	dull[here] = score;
	return NULL;
}

const char *round_read(int khz, int pci, enum ident_state *state)
{
	const char *e;
	*state = ident_no_mib;
	for (int j = 0; j < cells; j++) {
		const struct known *c = &known[j];
		if (c->khz != khz || c->pci != pci) continue;
		scan_quiet = true;
		e = timed() && c->set == base.set ? scan_near(khz, expected(c), 64) : scan_whole(khz, 320, 1.5e-6, 4);
		scan_quiet = false;
		if (e) return e;
		for (int k = 0; k < scan_many; k++) if (scan_found[k].pci == pci) return scan_identity(&scan_found[k], state);
	}
	return NULL;
}

const char *round_go(int discover_ms, const int *wanted_khz, int wanted, bool *brief)
{
	const char *e;
	static char line[240];		/* static: the Pico has 4 KB for the stack */
	static int khz[most];
	int reliable = 0, there = 0;
	bool familiar = false, same = false;	/* same: only a short look was asked for, and the most likely of the marked cells is there again */
	const struct known *first = NULL;
	const struct known *zero = NULL;
	uint32_t since = clock_us();
	rounds++, new = 0, base.valid = false, results = 0, elsewhere = false;
	if (cold_known) scan_expect(cold);
	for (int j = 0; j < cells; j++) known[j].found = known[j].looked = known[j].tried = false;

	/* The most likely cell at any time, then all others when they are due. If the chip has to be started anew meanwhile, its clock begins at zero, so
	 * once more. */
	for (int pass = 0; pass < tries && !timed(); pass++) {
		familiar = false;
		for (int j = 0; j < cells; j++) known[j].tried = false;
		for (int k = 0; k < tries && !familiar; k++) {
			const struct known *c = likely(brief && *brief && !first);
			if (!c) break;
			if (!first) first = c;
			const int at = c->khz;
			if ((e = scan_whole(at, 160, 3e-6, 2))) return e;
			for (int j = 0; j < cells; j++) known[j].tried |= known[j].khz == at;
			familiar = learn() > 0;
		}
		if (!familiar) break;
		if (!pass) cold = scan_crystal(), cold_known = true;
		/* First only the marked ones, if a short look was asked for; if the most likely of them is there, that is all */
		for (bool look = brief && *brief && first && first->marked; ; look = false) {
			for (int j = 0; j < cells && timed(); j++) {
				const struct known c = known[j];
				if (c.found || c.looked || c.set != base.set || (look && !c.marked)) continue;
				/* One that was missing already: now and then, and if nothing else has been heard at its time, a little more often */
				if (c.missed && rounds % 4 && (c.missed > 3 || heard_with(&c))) continue;
				if ((e = scan_near(c.khz, expected(&c), 64))) return e;
				if (!timed()) break;
				for (int i = 0; i < cells; i++) known[i].looked |= known[i].khz == c.khz && known[i].set == c.set && between(known[i].after_us, c.after_us) < 100;
				learn();
			}
			same = look && first->found;
			if (same || !look) break;
		}
	}
	/* A carrier that has fallen silent as a whole: at any time, in case its times have changed */
	const int n_carriers = carriers(khz);
	for (int k = 0; k < n_carriers && familiar && !same; k++) {
		int before = 0, now = 0;
		bool tried = false;
		for (int j = 0; j < cells; j++)
			if (known[j].khz == khz[k]) before += known[j].history && !known[j].missed, now += known[j].found, tried |= known[j].tried;
		if (!before || now || tried) continue;
		if ((e = scan_whole(khz[k], 160, 1.5e-6, 2))) return e;
		learn();
	}
	for (int j = 0; j < cells; j++)
		if (times(known[j].history & 0xf) > 2 && (known[j].looked || !familiar)) reliable++, there += known[j].found;
	const bool moved = reliable && !there;		/* single ones come and go anywhere */

	/* Somewhere else the same networks send on the same carriers, so these first */
	for (int k = 0; k < wanted && !same; k++) {
		bool have = false;
		for (int j = 0; j < cells; j++) have |= known[j].khz == wanted_khz[k];
		int at = 0;		/* searched in vain a while ago? */
		while (at < most_wanted - 1 && vain[at].khz && vain[at].khz != wanted_khz[k]) at++;
		if (have || (vain[at].khz == wanted_khz[k] && rounds - vain[at].round < 10)) continue;
		vain[at].khz = wanted_khz[k], vain[at].round = rounds;
		if ((e = scan_whole(wanted_khz[k], 640, 3e-6, 6))) return vain[at].khz = 0, e;		/* that was no search */
		learn();
		if (timed() && !cold_known) cold = scan_crystal(), cold_known = true;
	}
	if (moved) {
		const int n = carriers(khz);
		for (int k = 0; k < n; k++) {
			if ((e = scan_whole(khz[k], 320, 3e-6, 4))) return e;
			for (int j = 0; j < cells; j++) known[j].looked |= known[j].khz == khz[k];
			learn();
		}
	}
	const uint32_t known_ms = (clock_us() - since) / 1000;
	since = clock_us();

	/* A part of the unknown: by turns a known carrier at any time in the 5 ms, and a piece of the band */
	const int allowed = same ? 0 : discover_ms - owed_ms;
	while (allowed > 0 && (int)((clock_us() - since) / 1000) < allowed) {
		const int n = carriers(khz);
		if (whole_turn && n) {
			if ((e = scan_whole(khz[next_carrier++ % n], 640, 1.5e-6, 6))) return e;
			learn();
		} else for (int k = 0; k < at_a_time && (int)((clock_us() - since) / 1000) < allowed; k++) if ((e = discover())) return e;
		whole_turn = !whole_turn;
	}
	if (!same) owed_ms = discover_ms > 0 ? (int)((clock_us() - since) / 1000) - allowed : 0;
	if (owed_ms < 0) owed_ms = 0;

	/* The strongest cell first; its time is the others' zero */
	for (int k = 0; k < 2; k++) {
		const int from = results;
		for (int j = 0; j < cells; j++) {
			const struct known *const c = &known[j];
			if (!c->looked || c->found != !k) continue;
			int at = results++;
			for (; at > from && result[at - 1].level_db < c->level_db; at--) result[at] = result[at - 1];
			result[at] = (struct round_cell){c->khz, c->pci, c->snr_db, c->level_db, (float)c->after_us, k > 0, !k && !c->clear && c->rounds < 1, c->clear};
			if (at == from && !k) zero = c;
		}
	}
	for (int k = 0; k < results; k++) {
		const struct known *c = known;
		while (c->khz != result[k].khz || c->pci != result[k].pci) c++;
		result[k].after_us = zero && c->set == zero->set ? (float)within(c->after_us - zero->after_us) : -1;
	}
	elsewhere = moved;
	if (brief) *brief = same;

	int found = 0, missing = 0;
	for (int j = 0; j < cells; j++) {
		struct known *const c = &known[j];
		if (!c->looked) continue;
		c->history = (uint16_t)(c->history << 1 | c->found), c->missed = c->found ? 0 : c->missed + 1;
		found += c->found, missing += !c->found, c->rounds += c->found;
		/* The number of a weak cell that has been heard only once may be wrong. The same one again in another round is no chance. */
		if (c->found && !c->clear && c->rounds < 2) {
			snprintf(line, sizeof(line), "{\"khz\":%d,\"pci\":%d,\"unconfirmed\":true}", c->khz, c->pci);
			tell(line);
		}
		if (c->found) continue;
		snprintf(line, sizeof(line), "{\"khz\":%d,\"pci\":%d,\"missing\":%d}", c->khz, c->pci, c->missed);
		tell(line);
	}
	snprintf(line, sizeof(line), "{\"round\":%d,\"found\":%d,\"new\":%d,\"missing\":%d,\"remembered\":%d,\"moved\":%s,\"known_ms\":%lu,\"discover_ms\":%lu,\"band\":%d,\"jumps\":%d}", rounds, found, new,
		 missing, cells, moved ? "true" : "false", (unsigned long)known_ms, (unsigned long)(clock_us() - since) / 1000, 100 * step / band_steps, scan_jumps);
	tell(line);
	return NULL;
}
