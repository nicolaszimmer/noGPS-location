/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Which LTE cells send on a carrier, for a small processor: 150 KB of memory, and whole numbers wherever it takes long. The same method as
 * dsp/fold.c; see there. The input is what the Wi-Fi chip makes of a recording for one carrier (firmware-src/bcm43430.c, "narrow"): 1.02 million
 * values a second, 8 bits each for I and Q.
 *
 * First the search: records from anywhere in the 5 ms in which every cell sends its sync signals. Their matches with the three PSS add up at
 * their place in the 5 ms. Then the check, of each place found: records just when the sync signals come, so that every one of them
 * holds both. They give the cell's number, and it counts only if the SSS tells it clearly. */
#ifndef PICO_SYNC_H
#define PICO_SYNC_H
#include <stdbool.h>
#include <stdint.h>

enum { sync_values = 407,	/* of a whole recording, without the first, which is only half */
       sync_step = 20,		/* the chip's samples for one */
       check_values = 166, check_records = 64, twins = 2, most_cells = 3 * twins };
#define SYNC_PER_US 1.02

struct sync_place {
	int root;			/* 0..2: the number modulo 3 */
	float score;			/* noise reaches 6 */
	double first_us, period_us;	/* when a PSS begins, after the search's first record, by the chip's clock; and how often */
	double slow;			/* the chip's crystal: 5 ms take 5000 (1 + slow) of its microseconds */
	double sure_us;			/* where it is known best; the further away, the more an error of the crystal shifts it */
	double trust;			/* 0: this search has told the crystal. Else it was known better before: 1 / its error squared */
};

struct sync_cell {
	int pci;		/* -1: not clear */
	float sss, snr_db;	/* how clearly (noise reaches 3.5); the cell against everything else in its middle 1 MHz */
	bool second;		/* its PSS at the place's first_us is the frame's second one, of subframe 5 */
	float late;		/* values that its signals came later than expected; more than 2: not believed */
	float level_db;		/* the cell alone, in the chip's units. A real chip's gain is at times 10 dB lower after a start: snr_db stays */
};

void sync_init(void);
void *sync_room(int *bytes);	/* so much memory for something else, until the next sync_begin or check_begin */

/* The chip's own tones, from some records of the carrier. From then on they are cut out of all others. turn: as given to the chip for these records:
 * the tones move with it. */
void tones_begin(void);
void tones_for(int32_t turn);
void tones_add(const int8_t *iq, uint32_t began_us);		/* sync_values pairs, as for the search */
int tones_find(void);						/* how many */

void sync_begin(double slow, bool together);			/* what is known of the crystal; are all records from the same part of the 5 ms? */
void sync_add(const int8_t *iq, uint32_t begin_us);		/* sync_values pairs of I and Q */
int sync_find(struct sync_place *out, int most, double unsure);	/* unsure: how far off slow may be. The strongest first. */

void check_begin(const struct sync_place *place);
void check_beside(int root, double late_us);			/* another PSS that comes so much later or earlier, 5 us at most */
uint32_t check_when(uint32_t earliest_us);			/* the next record's begin; 20 (check_values + 1) samples are enough */
void check_add(const int8_t *iq, uint32_t begin_us);		/* check_values pairs */
void check_settle(void);					/* after some records: when the sync signals really come. Then records anew. */
/* What these records and those of the calls before say together; then records anew. less: bits that the chip has cut off the values.
 * All cells that send at the same moment show at once, two for each PSS at most: out[k] has the place's PSS plus k, modulo 3. */
void check_find(struct sync_cell out[most_cells], int less);
uint32_t sync_began(void);					/* the search's first record, by the chip's clock: what places count from */
const struct sync_place *check_place(void);			/* what the check has found out about time and crystal */
#endif
