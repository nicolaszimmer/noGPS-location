/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "scan.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bus.h"
#include "radio.h"
#include "sync.h"

enum { whole = 8192, late_by = 20, longest = 12000, groups = 4, places = 6, to_settle = 16, for_tones = 32, fresh_ms = 20000, too_long = 40000, stuck = 30000, a_jump = 300,
       patience = 45000000 /* us for a cell's message: what is not read by then costs more of the battery than it is worth */ };
#define RATE 20.4e6
#define WORTH_A_CHECK 5.5f
#define WORTH_REPORTING 4.2f	/* the SSS of something whose number stays unclear */
#define CLEAR 7.0f		/* the SSS of a cell that needs no more records */
#define ENOUGH 5.0f		/* and of one that does not get clearer with more: cells that send at the same moment disturb each other alike each time */
#define ONLY_A_TRACE 0.42f	/* that much of a cell's own score it leaves beside itself, and in the other two PSS */

static const struct scan_data *data;
static struct radio_files files;
static int channel, late, own_tones, again_tuned;
static int32_t quickest;	/* us from asking for a short record to its answer */
static int32_t apart, ahead;	/* the chip's clock against ours; how much earlier than its begin we ask for a record, us */
static bool compared;		/* since the chip was switched on */
static uint32_t jumped;		/* by how much its clock has jumped in all */
int scan_jumps;
/* The crystal's error (see sync.h) moves by some millionths while the chip gets warm. So: from which cell it is known, and since when. */
static double slow;
static int slow_khz;
static uint32_t slow_us;

/* ---- records ---- */

struct plan { int32_t turn; int less, samples, values; };

/* The chip's clock, by records that begin at once. That includes the way to the chip, so what is asked for then comes in time. The chip may
 * be busy with something else for a while, so the quickest counts. */
static const char *compare_clocks(void)
{
	int8_t iq[2 * 8];
	for (int k = 0; k < 5; k++) {
		uint32_t began;
		const uint32_t now = clock_us();
		const char *e = radio_ask(0, 400, 0, 15);
		if (e || (e = radio_take(iq, 8, &began))) return e;
		const int32_t a = (int32_t)(began - now), took = (int32_t)(clock_us() - now);
		if (!k || a - apart < 0) apart = a;
		if (!k || took < quickest) quickest = took;
	}
	compared = true;
	return NULL;
}

/* count records, each handed on while the chip works on the next one */
static const char *record(const struct plan *p, int count, uint32_t (*when)(uint32_t earliest), void (*add)(const int8_t *iq, uint32_t began))
{
	static int8_t iq[2][2 * sync_values];
	uint32_t began[2] = {0, 0};
	tones_for(p->turn);
	for (int k = 0, waited = 0; k < count; k++) {
		if (!go_on()) return "stopped";
		const uint32_t since = clock_us(), begin = when(clock_us() + (uint32_t)apart + (uint32_t)ahead);
		const char *e = radio_ask(begin ? begin : 1, p->samples, p->turn, p->less);
		if (k) add(iq[!(k & 1)], began[!(k & 1)]);
		if (e || (e = radio_take(iq[k & 1], p->values, &began[k & 1]))) return e;
		if ((int32_t)(began[k & 1] - begin) > late_by) {
			late++;
			if (ahead < longest) ahead += 200;
		}
		/* If the clocks were compared badly, the chip waits for a time that is far off */
		waited = clock_us() - since > too_long ? waited + 1 : 0;
		if (waited == 3 && (waited = 0, e = compare_clocks())) return e;
	}
	add(iq[(count - 1) & 1], began[(count - 1) & 1]);
	return NULL;
}

/* Records should cover all of the 5 ms alike: of the next four quarters of a millisecond the one that had the fewest */
static uint16_t covered[20];
static uint32_t anywhere(uint32_t earliest)
{
	int best = 0;
	for (int d = 1; d < 4; d++) if (covered[(earliest + 250u * (uint32_t)d) % 5000 / 250] < covered[(earliest + 250u * (uint32_t)best) % 5000 / 250]) best = d;
	const uint32_t t = earliest + 250u * (uint32_t)best;
	covered[t % 5000 / 250]++;
	return t;
}

/* Around a signal that comes every 5 ms: its begin up to 110 us earlier or later than expected is still well within the record. Not always at the
 * same place in it, as what the chip adds to every record is. */
static uint32_t due_us;
static uint32_t around(uint32_t earliest)
{
	static int nudge;
	nudge = (nudge + 37) % 100;
	const double period = 5000 * (1 + slow), n = ceil(((double)(int32_t)(earliest - due_us) + 115 + nudge) / period);
	return due_us + (uint32_t)(int64_t)llround(n * period) - (uint32_t)(115 + nudge);
}

/* ---- a carrier ---- */

static float squares;
static int many;
static uint32_t at_once(uint32_t earliest) { return earliest; }
static void measure(const int8_t *iq, uint32_t began)
{
	(void)began;
	for (int k = 0; k < 2 * sync_values; k++) squares += (float)(iq[k] * iq[k]);
	many += sync_values;
}

/* So many bits less that the values fill their 8 bits well: 25 to 35 on average */
static const char *find_level(struct plan *p)
{
	p->less = 15;
	for (int again = 0; again < 5; again++) {
		squares = 0, many = 0;
		const char *e = record(p, 2, at_once, measure);
		if (e) return e;
		const float level = sqrtf(squares / (float)many);
		int more = (int)lroundf(log2f(fmaxf(level, 0.5f) / 29));
		if (level > 100) more = 3;	/* most of it was cut off */
		if (!more) break;
		p->less += more;
		if (p->less < 0 || p->less > 28) return "nothing to hear, or far too much";
	}
	return NULL;
}

static int nearest_channel(int khz)
{
	int best = 0, least = 9000;
	for (int c = 2; c < 12; c++) {
		const int d = data->lo_mhz[c] ? abs(khz - 1000 * data->lo_mhz[c]) : least;
		const int cost = d < 1000 ? 8900 : d;	/* the oscillator itself disturbs what is next to it */
		if (d < 9000 && cost < least) best = c, least = cost;
	}
	return best;
}

static int lent_mhz;		/* the oscillator, if a channel has been lent another frequency */
static struct plan plan_for(int khz, double crystal, const struct plan *as)
{
	struct plan p = *as;
	const double off = 1e3 * khz - 1e6 * (lent_mhz ? lent_mhz : data->lo_mhz[channel]) - crystal * khz * 1e3;
	p.turn = (int32_t)(uint32_t)(int64_t)llround(-off / RATE * 4294967296.0);
	return p;
}

/* The chip's own tones around this carrier */
static const char *find_tones(const struct plan *p)
{
	tones_begin();
	memset(covered, 0, sizeof(covered));
	const char *e = record(p, for_tones, anywhere, tones_add);
	if (!e) own_tones = tones_find();
	return e;
}

/* How much later one place comes than another in the 5 ms, us */
static double off(const struct sync_place *a, const struct sync_place *b)
{
	const double periods = (a->first_us - b->first_us) / b->period_us;
	return (periods - round(periods)) * b->period_us;
}

/* Is it a cell, and which others send at the same moment? NULL: see c, else trouble */
static const char *check(int khz, const struct sync_place *place, const struct sync_place *all, int n, const struct plan *level, struct sync_cell c[most_cells])
{
	const char *e;
	struct plan p = plan_for(khz, place->slow, level);
	p.samples = sync_step * (check_values + 1), p.values = check_values;
	check_begin(place);
	for (int j = 0; j < n; j++) {
		const double later = off(&all[j], place);
		if (all[j].root != place->root && fabs(later) < 5 && all[j].score >= WORTH_A_CHECK) check_beside(all[j].root, later);
	}
	if ((e = record(&p, to_settle, check_when, check_add))) return e;
	check_settle();
	p.turn = plan_for(khz, check_place()->slow, level).turn;
	/* The SSS of all groups of records together; what is only chance does not get this far */
	static const float at_least[groups] = {3, 3.6f, 4.2f, ENOUGH};
	int same[most_cells] = {0}, last[most_cells] = {-1, -1, -1, -1, -1, -1};
	for (int g = 0; g < groups; g++) {
		if ((e = record(&p, check_records, check_when, check_add))) return e;
		check_find(c, p.less);
		bool more = false;
		int now[most_cells] = {0};
		for (int i = 0; i < most_cells; i++) {
			for (int q = 0; q < most_cells; q++) if (c[i].pci >= 0 && c[i].pci == last[q]) now[i] = same[q] + 1;	/* the first may become the second */
			more |= c[i].sss >= at_least[g] && (c[i].pci < 0 || c[i].sss < CLEAR);
		}
		for (int i = 0; i < most_cells; i++) same[i] = now[i], last[i] = c[i].pci;
		if (!more) break;
	}
	for (int i = 0; i < most_cells; i++) if (c[i].sss < CLEAR && (c[i].sss < ENOUGH || same[i] < groups - 2)) c[i].pci = -1;	/* the last three must agree */
	return NULL;
}

/* A strong cell's trace is no other cell */
static bool is_trace(const struct sync_place *place, const struct sync_place *cell)
{
	return fabs(off(place, cell)) < 40 && place->score < ONLY_A_TRACE * cell->score;
}

struct scan_cell scan_found[scan_most];
int scan_many, scan_starts;
bool scan_quiet;

/* Records at the times that when tells, and the cells in them, see scan_found. only: the first is enough, and nothing is reported. checks: so many
 * places at most; what sends at the same moment shows in one. NULL, or what is wrong */
static const char *find_cells(int khz, int records, uint32_t (*when)(uint32_t earliest), double crystal, double unsure, const struct plan *level, bool only, int checks, uint32_t took[2])
{
	const char *e;
	/* static: the Pico has 4 KB for the stack */
	static struct sync_place place[places];
	static struct sync_cell c[most_cells];
	static char line[200];
	int from[scan_most];			/* the place that a cell was found at */
	bool done[places] = {false};
	float unclear[places] = {0};
	uint32_t since = clock_us();
	const struct plan p = plan_for(khz, crystal, level);
	scan_many = 0;
	memset(covered, 0, sizeof(covered));
	if ((e = compare_clocks())) return e;
	sync_begin(crystal, when == around);
	if ((e = record(&p, records, when, sync_add))) return e;
	const int n = sync_find(place, places, unsure);
	took[0] += clock_us() - since, since = clock_us();
	for (int k = 0; k < n && place[k].score >= WORTH_A_CHECK; k++) {
		for (int j = 0; j < scan_many; j++) done[k] |= is_trace(&place[k], &place[from[j]]);
		if (done[k] || checks-- <= 0) continue;
		struct sync_place now = place[k];
		if (scan_many) now.period_us *= (1 + slow) / (1 + now.slow), now.slow = slow;	/* the crystal is known better by now */
		if (when == around) now.trust = 1 / (0.3e-6 * 0.3e-6);
		if ((e = check(khz, &now, place, n, level, c))) return e;
		const struct sync_place *const is = check_place();
		for (int i = 0; i < most_cells && scan_many < scan_most; i++) {
			bool again = false;
			for (int j = 0; j < scan_many; j++) again |= scan_found[j].pci == c[i].pci;	/* an echo */
			if (i == 0 && c[0].pci < 0) unclear[k] = c[0].sss;
			if (again || c[i].pci < 0) continue;
			if (!scan_many) slow = is->slow, slow_khz = khz, slow_us = clock_us();
			/* Its own place, if the search has seen it: that needs no check any more */
			int own = k;
			for (int j = 0; j < n; j++) if (place[j].root == c[i].pci % 3 && fabs(off(&place[j], &now)) < 8) own = j, done[j] = true, j = n;
			const double at = is->first_us + (double)(c[i].late - c[0].late) / SYNC_PER_US;
			from[scan_many] = own;
			scan_found[scan_many++] = (struct scan_cell){.khz = khz, .pci = c[i].pci, .at_us = sync_began() + (uint32_t)(int64_t)llround(at), .part_us = (float)(at - round(at)), .jumped = jumped,
								     .snr_db = c[i].snr_db, .level_db = c[i].level_db, .sss = c[i].sss, .second = c[i].second};
			if (only) return took[1] += clock_us() - since, NULL;
			if (scan_quiet) continue;
			snprintf(line, sizeof(line), "{\"khz\":%d,\"pci\":%d,\"snr_db\":%.1f,\"level_db\":%.1f,\"pss\":%.1f,\"sss\":%.1f,\"late\":%.1f}", khz, c[i].pci,
				 (double)c[i].snr_db, (double)c[i].level_db, (double)place[own].score, (double)c[i].sss, (double)c[i].late);
			tell(line);
		}
	}
	/* Something whose number stays unclear, unless the check of another place has shown it */
	for (int k = 0; k < n && !only && !scan_quiet; k++) {
		if (done[k] || unclear[k] < WORTH_REPORTING) continue;
		snprintf(line, sizeof(line), "{\"khz\":%d,\"unclear\":true,\"pci_mod_3\":%d,\"pss\":%.1f,\"sss\":%.1f}", khz, place[k].root, (double)place[k].score, (double)unclear[k]);
		tell(line);
	}
	took[1] += clock_us() - since;
	return NULL;
}

/* The chip's clock may begin anew with a change of channel: on the real chip it did when a channel had been lent another frequency. So the clocks are compared
 * right before and right after, and scan_jumped tells by how much all times from before have to be moved. That is good to some 10 us.
 *
 * Sometimes the chip is stuck after that: then it needs 0.1 s for each request, most likely because it waits for the end of a Wi-Fi packet that is
 * none. Another change of channel ends that, or a new start. */
static const char *tune(int c)
{
	const char *e = NULL;
	if (compared && (e = compare_clocks())) return e;
	for (int k = 0; k < 6; k++) {
		if (k == 3 && (scan_stop(), scan_starts++, compared = false, e = radio_start(&files))) return e;
		const bool before = compared;
		const int32_t was = apart;
		if ((k && (e = radio_tune(1))) || (e = radio_tune(c)) || (e = compare_clocks())) return e;
		if (before && abs(apart - was) > a_jump) jumped += (uint32_t)(apart - was), scan_jumps++;
		channel = c;
		if (quickest < stuck) return NULL;
		again_tuned++;
	}
	return "the chip is stuck";
}

/* Tunes to a carrier and prepares for it */
static const char *go_to(int khz, struct plan *level)
{
	const char *e;
	const int c = nearest_channel(khz);
	if (!c) return "out of reach";
	if (c != channel && (e = tune(c))) return e;
	*level = (struct plan){.samples = whole, .values = sync_values};
	*level = plan_for(khz, slow, level);
	if ((e = compare_clocks()) || (e = find_level(level))) return e;
	return find_tones(level);
}

/* A cell whose time is known only roughly, or not at all if !timed, on the channel that is set. there: found; then its time is exact again. */
static const char *find_again(struct scan_cell *cell, bool timed, bool *there)
{
	struct plan level = {.samples = whole, .values = sync_values};
	uint32_t took[2] = {0, 0};
	const bool quiet = scan_quiet;
	const char *e;
	level = plan_for(cell->khz, slow, &level);
	if ((e = find_level(&level)) || (e = find_tones(&level))) return e;
	due_us = cell->at_us + (jumped - cell->jumped);
	scan_quiet = true;
	for (int k = timed ? 0 : 1; k < 2 && !e && !*there; k++) {
		e = k ? find_cells(cell->khz, 640, anywhere, slow, 1.5e-6, &level, false, 4, took) : find_cells(cell->khz, 64, around, slow, 0, &level, false, 2, took);
		for (int j = 0; j < scan_many && !*there; j++) if (scan_found[j].pci == cell->pci) *cell = scan_found[j], *there = true;
	}
	scan_quiet = quiet;
	return e;
}

/* The oscillator beside the carrier: far enough from its middle, where the MIB is, and so near that all of 20 MHz is still in the record. So one of the
 * channels has to do without its own frequency meanwhile. */
const char *scan_identity(const struct scan_cell *c, enum ident_state *state)
{
	enum { pss_us = 433, near_us = 8000 };		/* in its subframe; so long before a record the chip is asked for it */
	const int lent = channel == 11 ? 10 : 11, up = (c->khz + 999) / 1000, lo = 1000 * up - c->khz >= 500 ? up : up == c->khz / 1000 ? up + 1 : up - 1;
	const int starts = scan_starts;
	static struct scan_cell cell;			/* it may be one of scan_found, which changes */
	int bytes;
	const char *e;
	const uint32_t since = clock_us();
	bool there;
	*state = ident_no_mib, cell = *c, c = &cell;
	if ((e = radio_lend(lent, data->lo_mhz[lent], lo)) || (e = tune(lent))) return e;
	lent_mhz = lo;
	there = false, e = find_again(&cell, starts == scan_starts, &there);
	void *const room = sync_room(&bytes);
	if (!e && bytes < ident_room()) e = "too little memory";
	if (!e && there) {
		uint32_t earliest = clock_us(), began;
		ident_begin(room, c->pci, c->at_us - pss_us - (c->second ? 5000 : 0), slow, 1e3 * c->khz - 1e6 * lo - slow * c->khz * 1e3);
		do {
			if (!go_on()) { e = "stopped"; break; }
			earliest = clock_us() + (uint32_t)apart + (uint32_t)ahead;
			const uint32_t begin = ident_next(earliest);
			while ((int32_t)(begin - (uint32_t)apart - clock_us()) > near_us) rest_ms(1);
			if ((e = radio_record(begin ? begin : 1, ident_record(), &began))) break;
			if ((int32_t)(began - begin) > late_by && ahead < longest) ahead += 200;
			*state = ident_add(began);
		} while (*state == ident_more && clock_us() - since < patience);
	}
	/* The search needs its channel again */
	lent_mhz = 0;
	const char *f = radio_lend(lent, data->lo_mhz[lent], 0);
	channel = 0;
	if (e || f) return e ? e : f;
	static const char *const how[] = {"took too long", "read", "no MIB", "no SIB1", "SIB1 not clear"};
	static char line[320];
	static const struct ident_trace none;
	const struct ident_trace *t = there ? ident_how() : &none;
	const struct ident *i = ident_result();
	int n = snprintf(line, sizeof(line), "{\"khz\":%d,\"pci\":%d,\"message\":\"%s\",\"records\":[%d,%d,%d],\"late\":%d,\"mib_score\":%.1f,\"offset_hz\":%.0f,\"late_us\":%.1f,\"jumps\":%d,\"ms\":%lu", c->khz, c->pci,
			 there ? how[*state] : "not found again", t->mib_records, t->control_records, t->data_records, t->late, (double)t->mib_score, (double)t->offset_hz, (double)t->late_us, scan_jumps, (unsigned long)(clock_us() - since) / 1000);
	if (*state == ident_done)
		n += snprintf(line + n, sizeof(line) - (size_t)n, ",\"plmn\":\"%03d-%0*d\",\"tac\":%u,\"cell_id\":%u,\"band\":%d,\"prb\":%d,\"ports\":%d", i->mcc, i->mnc_digits, i->mnc, i->tac, i->cell_id, i->band, i->prb,
			      i->ports);
	snprintf(line + n, sizeof(line) - (size_t)n, "}");
	tell(line);
	return NULL;
}

/* The crystal, by a short search for a cell: from what it was last outwards, up to 12 ppm. The search bridges the steps. */
static const char *find_crystal(int khz, bool *found)
{
	struct plan level;
	uint32_t took[2] = {0, 0};
	const double last = slow;
	const char *e = go_to(khz, &level);
	*found = false;
	for (int k = 0; k < 17 && !e && !*found; k++) {
		const double guess = last + (k + 1) / 2 * (k & 1 ? -1.5e-6 : 1.5e-6);
		if (fabs(guess) < 13e-6) e = find_cells(khz, 160, anywhere, guess, 3e-6, &level, true, places, took), *found = !e && scan_many;
		/* A strong cell shows with a wrong guess, too, but then what the check makes of it may be anything */
		if (*found && fabs(slow - guess) > 3.5e-6) *found = false, slow = last;
	}
	return e;
}

const char *scan_start(const struct scan_data *d)
{
	if (memcmp(d->magic, "P5PICO1", 8)) return "the data are missing";
	files = (struct radio_files){.firmware = (const uint8_t *)(d + 1), .firmware_bytes = d->bytes[0], .settings_bytes = d->bytes[1], .channels_bytes = d->bytes[2]};
	files.settings = files.firmware + ((files.firmware_bytes + 3) & ~3u), files.channels = files.settings + ((files.settings_bytes + 3) & ~3u);
	data = d, channel = 0, ahead = 500, slow_us = clock_us() - 1000 * fresh_ms;	/* it cools down while it is off */
	sync_init();
	scan_starts++, compared = false;
	return radio_start(&files);
}

void scan_stop(void) { chip_on(false); }

const char *scan_rates(void)
{
	again_tuned = 0;
	for (int c = 2; c < 12; c++) {
		char line[80];
		float mega;
		const char *e = tune(c);
		if (e || (e = radio_rate(&mega))) return e;
		snprintf(line, sizeof(line), "{\"channel\":%d,\"mhz\":%d,\"rate\":%.2f,\"again\":%d}", c, data->lo_mhz[c], (double)mega, again_tuned);
		tell(line);
	}
	return NULL;
}

uint32_t scan_jumped(void) { return jumped; }
double scan_crystal(void) { return slow; }
void scan_expect(double crystal) { slow = crystal; }

const char *scan_whole(int khz, int records, double unsure, int checks)
{
	struct plan level;
	uint32_t took[2] = {0, 0};
	bool sure = slow_khz;
	const char *e = NULL;
	scan_many = 0;
	if (!sure && (e = find_crystal(khz, &sure))) return e;
	if (!sure || (e = go_to(khz, &level))) return e;
	return find_cells(khz, records, anywhere, slow, unsure, &level, false, checks, took);
}

const char *scan_near(int khz, uint32_t at_us, int records)
{
	struct plan level;
	uint32_t took[2] = {0, 0};
	const int starts = scan_starts;
	const uint32_t before = jumped;
	scan_many = 0;
	const char *e = go_to(khz, &level);
	due_us = at_us + (jumped - before);
	if (e || scan_starts != starts) return e;	/* its clock began anew: nobody knows when to listen */
	return find_cells(khz, records, around, slow, 0, &level, false, 2, took);	/* too short to tell the crystal better than it is known */
}

const char *scan_glance(int khz, int records, float *score, uint32_t *at_us)
{
	const char *e;
	struct sync_place place = {.score = 0};
	struct plan p = {.samples = whole, .values = sync_values};
	const int c = nearest_channel(khz);
	if (!c) return "out of reach";
	if (c != channel && (e = tune(c))) return e;
	p = plan_for(khz, slow, &p);
	tones_begin();
	if ((e = compare_clocks()) || (e = find_level(&p))) return e;
	memset(covered, 0, sizeof(covered));
	sync_begin(slow, false);
	if ((e = record(&p, records, anywhere, sync_add))) return e;
	*score = sync_find(&place, 1, slow_khz ? 3e-6 : 13e-6) ? place.score : 0;
	*at_us = sync_began() + (uint32_t)(int64_t)llround(place.first_us);
	if (!slow_khz && *score > 7) slow = place.slow;	/* the first idea of the crystal */
	return NULL;
}

const char *scan_carrier(int khz, int records)
{
	const char *e = NULL;
	struct plan level;
	uint32_t took[2] = {0, 0}, crystal_us = clock_us();
	bool sure = slow_khz && clock_us() - slow_us < 1000 * fresh_ms;
	const bool fresh = !sure;
	char line[240];
	if (!nearest_channel(khz)) return "out of reach";
	late = again_tuned = 0;
	if (!sure && slow_khz && slow_khz != khz && (e = find_crystal(slow_khz, &sure))) return e;	/* where a cell was before */
	if (!sure && (e = find_crystal(khz, &sure))) return e;
	crystal_us = clock_us() - crystal_us;
	int n = 0;
	if (sure) {
		if ((e = go_to(khz, &level))) return e;
		if ((e = find_cells(khz, records, anywhere, slow, 1.5e-6, &level, false, places, took))) return e;
		n = scan_many;
		if (!n && fresh) slow_us = clock_us() - 1000 * fresh_ms;	/* the cell that told the crystal is not there with it: then it is not known */
	}
	snprintf(line, sizeof(line), "{\"khz\":%d,\"cells\":%d,\"records\":%d,\"late\":%d,\"ahead_us\":%ld,\"tones\":%d,\"again\":%d,\"crystal_ppm\":%.2f,\"crystal_ms\":%lu,\"search_ms\":%lu,\"check_ms\":%lu}",
		 khz, n, records, late, (long)ahead, own_tones, again_tuned, slow * 1e6, (unsigned long)crystal_us / 1000, (unsigned long)took[0] / 1000, (unsigned long)took[1] / 1000);
	tell(line);
	return NULL;
}

const char *scan_who(int khz, int pci)
{
	static struct scan_cell found[scan_most];
	const char *e = scan_carrier(khz, 640);
	const int n = scan_many;
	memcpy(found, scan_found, sizeof(found));
	for (int k = 0; k < n && !e; k++) {
		enum ident_state state;
		if (pci < 0 || found[k].pci == pci) e = scan_identity(&found[k], &state);
	}
	return e;
}
