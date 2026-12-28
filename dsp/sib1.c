/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* SIB1 (36.331 SystemInformationBlockType1, UPER): every PLMN, TAC, cell identity, barred, band, and when the other system
 * information comes. */
#include "scan.h"
#include "uper.h"

static int digits(struct uper *u, int n)
{
	int v = 0;
	for (int i = 0; i < n; i++) v = 10 * v + (int)get(u, 4);
	return v;
}

int sib1_cell(const uint8_t *b, int size, struct sib1_info *out)
{
	static const int periods[8] = {8, 16, 32, 64, 128, 256, 512}, windows[8] = {1, 2, 5, 10, 15, 20, 40};
	static const uint8_t later[] = {19, 20, 21, 24, 25, 26, 26, 27, 28, 29, 30, 31, 32, 33};	/* the second 26 is "26a" */
	struct uper u = {b, 0, 8 * size, false};
	*out = (struct sib1_info){0};
	if (get(&u, 2) != 1) return -1; /* BCCH-DL-SCH: c1, systemInformationBlockType1 */
	const unsigned optional = get(&u, 3); /* p-Max, tdd-Config, nonCriticalExtension */
	const bool csg = get(&u, 1);
	out->nplmn = (int)get(&u, 3) + 1;
	if (out->nplmn > 6) return -1; /* PLMN-IdentityList: 1..6 */
	for (int i = 0, mcc = -1; i < out->nplmn; i++) {
		if (get(&u, 1)) mcc = digits(&u, 3); /* absent: the previous one */
		const int n = (int)get(&u, 1) + 2;
		out->plmn[i].mcc = mcc;
		out->plmn[i].mnc = digits(&u, n);
		out->plmn[i].mnc_digits = n;
		skip(&u, 1); /* cellReservedForOperatorUse */
	}
	out->tac = get(&u, 16);
	out->cell_id = get(&u, 28);
	out->barred = get(&u, 1) == 0;
	skip(&u, 2); /* intraFreqReselection, csg-Indication */
	if (csg) skip(&u, 27);
	const bool level_offset = get(&u, 1);
	skip(&u, 6); /* q-RxLevMin */
	if (level_offset) skip(&u, 3);
	if (optional & 4) skip(&u, 6); /* p-Max */
	out->band = (int)get(&u, 6) + 1; /* 64: a band above 64, in an extension (not read) */
	out->tdd = (optional & 2) != 0;
	if (u.bad) return -1;

	/* The timetable. Should it not be readable, the cell is still known. */
	int n = (int)get(&u, 5) + 1;
	for (int i = 0; i < n; i++) {
		out->si[i].period = periods[get(&u, 3)];
		if (!out->si[i].period) u.bad = true;
		out->si[i].sibs = i == 0 ? 1U << 2 : 0; /* SIB2 is always in the first and not listed */
		for (int left = (int)get(&u, 5); left > 0; left--) {
			if (!get(&u, 1)) {
				out->si[i].sibs |= 1ULL << (3 + get(&u, 4));
			} else {
				const unsigned k = get(&u, 7);
				if (k < sizeof(later)) out->si[i].sibs |= 1ULL << later[k];
			}
		}
	}
	if (out->tdd) out->uplink = (int)get(&u, 3), skip(&u, 4);
	out->window = windows[get(&u, 3)];
	skip(&u, 5); /* systemInfoValueTag */
	if (u.bad || !out->window) out->window = 0, n = 0;
	out->nsi = n;
	return 0;
}
