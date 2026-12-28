/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* The other system information (36.331 SystemInformation, UPER), as far as it names neighbours: SIB4 the cells on the same
 * carrier, SIB5 the operator's other LTE carriers. A message can hold several blocks, and only reading one shows where the
 * next begins: hence SIB2 and SIB3, whose fields are only passed over. */
#include "scan.h"
#include "uper.h"

static const int widths[8] = {6, 15, 25, 50, 75, 100, 0, 0};

static void sib2(struct uper *u)
{
	const bool more = get(u, 1), barring = get(u, 1), mbsfn = get(u, 1);
	if (barring) {
		const bool signalling = get(u, 1), data = get(u, 1);
		skip(u, 1);
		if (signalling) skip(u, 4 + 3 + 5);
		if (data) skip(u, 4 + 3 + 5);
	}
	/* radioResourceConfigCommon */
	const bool radio_more = get(u, 1), rach_more = get(u, 1), group_a = get(u, 1);
	skip(u, 4);
	if (group_a) {
		const bool group_more = get(u, 1);
		skip(u, 4 + 2 + 3);
		skip_additions(u, group_more);
	}
	skip(u, 2 + 4 + 4 + 3 + 3 + 3);
	skip_additions(u, rach_more);
	skip(u, 2);			/* BCCH */
	skip(u, 2 + 3);			/* PCCH */
	skip(u, 10 + 6 + 1 + 4 + 7);	/* PRACH */
	skip(u, 7 + 2);			/* PDSCH */
	skip(u, 2 + 1 + 7 + 1 + 1 + 5 + 1 + 3);	/* PUSCH */
	skip(u, 2 + 7 + 3 + 11);	/* PUCCH */
	if (get(u, 1)) skip(u, 1 + 3 + 4 + 1);	/* sounding */
	skip(u, 8 + 3 + 5 + 5 * 2 + 3);	/* uplink power */
	skip(u, 1);			/* uplink cyclic prefix */
	skip_additions(u, radio_more);
	const bool timers_more = get(u, 1);
	skip(u, 6 * 3);
	skip_additions(u, timers_more);
	const bool uplink = get(u, 1), uplink_width = get(u, 1);
	skip(u, 16 * uplink + 3 * uplink_width + 5);
	if (mbsfn)
		for (int n = (int)get(u, 3) + 1; n > 0; n--) {
			skip(u, 3 + 3);
			skip(u, get(u, 1) ? 24 : 6);
		}
	skip(u, 3);
	skip_additions(u, more);
}

static void sib3(struct uper *u)
{
	const bool more = get(u, 1), speed = get(u, 1);
	skip(u, 4 + speed * (3 + 3 + 4 + 4 + 2 + 2));
	skip(u, get(u, 1) * 5 + 5 + 3);
	const bool power = get(u, 1), search = get(u, 1), width = get(u, 1), by_speed = get(u, 1);
	skip(u, 6 + 6 * power + 5 * search + 3 * width + 1 + 2 + 3 + 4 * by_speed);
	skip_additions(u, more);
}

static void add(struct named_cells *to, unsigned pci)
{
	if (to->n < most_named) to->pci[to->n++] = (short)pci;
}

/* PhysCellIdRange: cells phones shall not take */
static void skip_range(struct uper *u) { skip(u, get(u, 1) ? 9 + 4 : 9); }

static void sib4(struct uper *u, struct si_info *out)
{
	const bool more = get(u, 1), cells = get(u, 1), excluded = get(u, 1), csg = get(u, 1);
	if (cells)
		for (int n = (int)get(u, 4) + 1; n > 0; n--) {
			const bool cell_more = get(u, 1);
			add(&out->own, get(u, 9));
			skip(u, 5);
			skip_additions(u, cell_more);
		}
	if (excluded)
		for (int n = (int)get(u, 4) + 1; n > 0; n--) skip_range(u);
	if (csg) skip_range(u);
	skip_additions(u, more);
}

/* InterFreqCarrierFreqInfo, or its version of release 12, which has numbers of 18 bits */
static void carrier(struct uper *u, bool r12, struct si_info *out)
{
	const bool more = get(u, 1), power = get(u, 1), by_speed = get(u, 1), priority = get(u, 1), offset = get(u, 1), cells = get(u, 1),
		   excluded = get(u, 1);
	const unsigned later = r12 ? get(u, 6) : 0;
	int i = out->ncarriers;
	if (i == most_carriers) i--, u->bad = true;	/* at most 8 + 8 */
	out->carrier[i].earfcn = (int)get(u, r12 ? 18 : 16);
	skip(u, 6 + 6 * power + 3 + 4 * by_speed + 5 + 5);
	out->carrier[i].prb = widths[get(u, 3)];
	skip(u, 1);
	out->carrier[i].priority = priority ? (int)get(u, 3) : -1;
	skip(u, 2 + 5 * offset);
	if (cells)
		for (int n = (int)get(u, 4) + 1; n > 0; n--) {
			add(&out->carrier[i].cells, get(u, 9));
			skip(u, 5);
		}
	if (excluded)
		for (int n = (int)get(u, 4) + 1; n > 0; n--) skip_range(u);
	if (later & 32) skip(u, 5);		/* q-QualMin */
	if (later & 16) skip(u, 5 + 5);		/* threshX-Q */
	if (later & 8) skip(u, 5);		/* q-QualMinWB */
	if (later & 4) skip(u, 8 * ((int)get(u, 3) + 1));	/* multiBandInfoList; reducedMeasPerformance needs no bit */
	if (later & 1) skip(u, 5);		/* q-QualMinRSRQ-OnAllSymbols */
	skip_additions(u, more);
	out->ncarriers = i + 1;
}

/* 65535 stands for a number above 65535, which follows in an extension of an extension (since release 9) */
static void long_numbers(struct uper *u, struct si_info *out)
{
	struct uper in = get_open(u);
	const bool bands = get(&in, 1);
	if (!get(&in, 1)) return;
	if (bands)
		for (int n = (int)get(&in, 3) + 1; n > 0; n--)
			if (get(&in, 1)) skip(&in, 6 * ((int)get(&in, 3) + 1));
	const bool numbers = get(&in, 1);
	skip(&in, 1);
	if (!numbers) return;
	const int count = (int)get(&in, 3) + 1;
	for (int i = 0; i < count && i < out->ncarriers; i++) {
		const bool number = get(&in, 1), more_bands = get(&in, 1);
		const int earfcn = number ? 65536 + (int)get(&in, 18) : 0;
		if (more_bands)
			for (int n = (int)get(&in, 3) + 1; n > 0; n--)
				if (get(&in, 1)) skip(&in, 8);
		if (number && !in.bad && out->carrier[i].earfcn == 65535) out->carrier[i].earfcn = earfcn;
	}
}

static void sib5(struct uper *u, struct si_info *out)
{
	const bool more = get(u, 1);
	out->ncarriers = 0;
	for (int n = (int)get(u, 3) + 1; n > 0; n--) carrier(u, false, out);
	if (!more) return;
	const uint64_t map = get_additions(u);
	for (int i = 0; i < 64; i++) {
		if (!(map >> i & 1)) continue;
		struct uper in = get_open(u);
		if (i == 0) {
			long_numbers(&in, out);
		} else if (i == 1) {	/* release 12: interFreqCarrierFreqList-v1250, interFreqCarrierFreqListExt */
			const bool changes = get(&in, 1), list = get(&in, 1);
			if (changes)
				for (int n = (int)get(&in, 3) + 1; n > 0; n--) {
					skip(&in, 1);	/* reducedMeasPerformance: its being there is all */
					if (get(&in, 1)) skip(&in, 5);
				}
			if (list)
				for (int n = (int)get(&in, 3) + 1; n > 0; n--) carrier(&in, true, out);
			u->bad |= in.bad;
		}
	}
}

int si_read(const uint8_t *b, int size, struct si_info *out)
{
	struct uper u = {b, 0, 8 * size, false};
	*out = (struct si_info){0};
	if (get(&u, 3) != 0) return -1;	/* BCCH-DL-SCH: c1, systemInformation, release 8 */
	skip(&u, 1);			/* an extension at the end */
	for (int n = (int)get(&u, 5) + 1; n > 0; n--) {
		if (get(&u, 1)) {	/* a later kind; it says how long it is */
			static const uint8_t later[] = {12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 24, 25, 26, 26, 27, 28, 29, 30, 31, 32, 33};
			const unsigned k = get(&u, 7);
			(void)get_open(&u);
			if (!u.bad && k < sizeof(later)) out->sibs |= 1ULL << later[k];
			continue;
		}
		const int sib = 2 + (int)get(&u, 4);
		if (sib == 2) sib2(&u);
		else if (sib == 3) sib3(&u);
		else if (sib == 4) sib4(&u, out);
		else if (sib == 5) sib5(&u, out);
		if (u.bad) return -1;
		out->sibs |= 1ULL << sib;
		if (sib > 5) {		/* its end is not known, so nothing after it can be read */
			out->rest = n > 1;
			break;
		}
	}
	return u.bad ? -1 : 0;
}
