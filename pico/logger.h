/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* What a Pico on its own does every few minutes: a round (round.h), and what it heard goes into the log (log.h). */
#ifndef PICO_LOGGER_H
#define PICO_LOGGER_H
#include <stdint.h>

#include "log.h"
#include "scan.h"

enum log_reason { by_power = 0, by_hanging = 1, by_clearing = 2, by_returning = 3 };	/* hanging: it did not come to an end and was started anew; clearing: no start,
										 * but the log begins here. So the starts are never counted from 1 again. returning: neither, it goes on after
										 * an upload, and what it knew is in the log */
void logger_begin(uint32_t seconds, uint16_t boot, enum log_reason why);
void logger_clock(uint32_t seconds, uint32_t unix_s);	/* somebody who knows the time tells it */
void logger_rested(uint32_t seconds, uint32_t slept_s, int mv, int tenth_ma);	/* what the battery gave while the Pico slept until now */
void logger_trouble(const char *what, uint32_t seconds);	/* into the log, unless it is NULL */
void logger_sent(uint32_t seconds, uint16_t upto_boot, uint32_t upto_seconds);	/* the server has all observations up to this one */
/* The chip is switched on, and off again. NULL, or what went wrong; that is in the log, too, but for "stopped". */
const char *logger_observe(const struct scan_data *data, const struct log_settings *s, uint32_t (*seconds)(void));
/* every, status, battery, log, clear, time: see main.c. words: the rest of the line. false: no such command; wrong: NULL, or what is wrong */
bool logger_obeys(const char *what, char *words, uint32_t seconds, const char **wrong);
#endif
