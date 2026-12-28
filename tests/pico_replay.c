/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* The Pico's reader (pico/ident.c) on real signals: on a recording of 'probe --cells', by a Pico or a Zero. Those have records of the same places of the frame,
 * in another order; so of each start it takes the next one that it would have asked for.
 *   pico_replay --crystal ppb records.bin places.bin khz pci      (as for lte_stack)
 * Says how often it read the message and with how many records, begun at many places of the recording. Of what it read only the operator, and whether it was
 * always the same cell. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../pico/ident.h"

struct place { double at_us; int32_t frame, sf; };

int main(int argc, char **argv)
{
	struct { char magic[8]; uint32_t samples, count; double lo, rate; } h;
	double slow = 0;
	if (argc > 2 && !strcmp(argv[1], "--crystal")) slow = -atof(argv[2]) * 1e-9, argc -= 2, argv += 2;
	if (argc != 5) return fprintf(stderr, "usage: pico_replay --crystal ppb records.bin places.bin khz pci\n"), 2;
	FILE *f = fopen(argv[1], "rb"), *g = fopen(argv[2], "rb");
	if (!f || !g || fread(&h, sizeof(h), 1, f) != 1 || memcmp(h.magic, "P5LTE2", 6) || h.samples != ident_values || fabs(h.rate - 20.4e6) > 1) return fprintf(stderr, "no such recording\n"), 1;
	const int khz = atoi(argv[3]), pci = atoi(argv[4]), n = (int)h.count, starts = 12;
	struct place *p = malloc(sizeof(*p) * (size_t)n);
	if (fread(p, sizeof(*p), (size_t)n, g) != (size_t)n) return fprintf(stderr, "the places do not fit\n"), 1;
	void *room = malloc((size_t)ident_room());
	const double frame = 10000 * (1 + slow), hz = khz * 1e3 - h.lo - slow * khz * 1e3;
	int read = 0;
	double moved = 0;		/* the recording ran for minutes by what was known at its begin: how far the frames have moved since */
	unsigned cell = 0, same = 0;
	for (int s = 0; s < starts; s++) {
		static const char *const how[] = {"not enough records", "read", "no MIB", "no SIB1", "SIB1 not clear"};
		const int from = s * n / starts;
		const uint32_t zero = 1000000, start = zero + (uint32_t)lround(moved);	/* begins anew at each start: the chip's clock would run over */
		ident_begin(room, pci, start, slow, hz);
		enum ident_state e = ident_more;
		int i = from, used = 0;
		for (; i < n && e == ident_more; i++) {
			const uint32_t begun = zero + (uint32_t)(int64_t)llround((p[i].frame - p[from].frame) * frame + p[i].sf * frame / 10 + p[i].at_us), want = ident_next(begun - 40);
			if (abs((int32_t)(want - begun)) > 14) continue;
			if (fseek(f, (long)sizeof(h) + 4L * ident_values * i, SEEK_SET) || fread(ident_record(), 4, ident_values, f) != ident_values) return fprintf(stderr, "the recording is too short\n"), 1;
			e = ident_add(begun), used++;
		}
		const struct ident_trace *t = ident_how();
		const struct ident *c = ident_result();
		printf("from record %4d: %s; %d records (%d MIB, %d control, %d data) of %d; MIB score %.1f, oscillator %+.0f Hz, frames %+.1f us", from, how[e], used, t->mib_records, t->control_records,
		       t->data_records, i - from, (double)t->mib_score, (double)t->offset_hz, (double)t->late_us);
		if (e == ident_done) {
			printf("; %03d-%0*d, %d blocks, %d antennas", c->mcc, c->mnc_digits, c->mnc, c->prb, c->ports);
			if (!read++) cell = c->cell_id;
			moved = (double)(int32_t)(start - zero) + (double)t->late_us;
			same += c->cell_id == cell;
		}
		puts("");
	}
	printf("read %d of %d times%s\n", read, starts, !read ? "" : same == (unsigned)read ? ", always the same cell" : ", NOT ALWAYS THE SAME CELL");
	return 0;
}
