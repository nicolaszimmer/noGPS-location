/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef PICO_SLEEP_H
#define PICO_SLEEP_H
#include <stdint.h>
/* Until that time by time_us_64: only its timer and what is in the memory stay on. USB is off meanwhile, so not with a computer on it. */
void sleep_deep(uint64_t until_us);
#endif
