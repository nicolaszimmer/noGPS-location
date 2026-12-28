/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* LTE's error correction for a processor without floating point: the same codes as dsp/fec.c, in whole numbers. Soft bits: above 0 for a 0. */
#ifndef PICO_DECODE_H
#define PICO_DECODE_H
#include <stdbool.h>
#include <stdint.h>

#include "../dsp/lte.h"

/* The tail-biting code of MIB and control messages: n bits from 3 streams of n soft bits, one stream after the other */
void conv_decode(const int16_t *soft, int n, uint8_t *bits);

/* The turbo code. d: 3 (k + 4) soft bits as lte_turbo_encode puts them. True: the checksum is right; then the bits are in c, fillers first. */
struct turbo {
	int16_t before[LTE_TURBO_MAX + 4][8];
	int16_t x[LTE_TURBO_MAX + 3], z[2][LTE_TURBO_MAX + 3], known[LTE_TURBO_MAX], extra[LTE_TURBO_MAX];
	uint16_t mixed[LTE_TURBO_MAX];
	uint8_t c[LTE_TURBO_MAX];
};
bool turbo_decode(struct turbo *t, const int32_t *d, int k, int filler);
#endif
