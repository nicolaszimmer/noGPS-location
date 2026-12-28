/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef PICO_BATTERY_H
#define PICO_BATTERY_H
#include <stdbool.h>
/* The battery under the Pico, if its board measures it: an INA219 at 0x43 on GP2 and GP3 with 10 mOhm, as on Seengreat's "Pico UPS 18650".
 * Without such a board all of this does nothing. */
void battery_open(void);
void battery_look(void);			/* from a timer, every half second or so; it never waits */
void battery_begin(void);			/* measures from now on, */
bool battery_end(int *mv, int *tenth_ma);	/* until now: the means; above 0: into the battery. false: nothing measured */
/* What the Pico takes asleep: the INA219 goes on measuring by itself, and keeps what the last 0.14 s were until somebody asks. So: right before, and right after. */
void battery_rest(void);
bool battery_rested(int *mv, int *tenth_ma);
#endif
