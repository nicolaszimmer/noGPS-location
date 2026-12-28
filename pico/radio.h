/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* The Wi-Fi chip as a receiver for LTE: what pi5scan/pico.py does from a computer, on the Pico itself. Receives only: nothing in here
 * asks the chip to transmit, and the patched firmware plays no test tones (pi5scan/cyw43439.py).
 * Every function returns NULL, or what is wrong. */
#ifndef PICO_RADIO_H
#define PICO_RADIO_H
#include <stdint.h>

struct radio_files {	/* made by 'pi5-lte-scan pico --data', see there */
	const uint8_t *firmware, *settings, *channels;
	uint32_t firmware_bytes, settings_bytes, channels_bytes;
};

const char *radio_start(const struct radio_files *files);	/* on Wi-Fi channel 1 */
const char *radio_tune(int channel);		/* 2 to 11: the patch's frequencies. The gain stays the same from then on. */

/* One recording: samples of 20.4 million a second, from that microsecond of the chip's clock on (0: now). The answer is what is within 1 MHz
 * around a carrier: turn: 2^32 times the carrier's distance from the oscillator, over the sample rate. less: how many bits to cut off. One value for 20
 * samples. Asking and taking are apart: the chip needs some milliseconds. */
const char *radio_ask(uint32_t begin_us, int samples, int32_t turn, int less);
const char *radio_take(int8_t *iq, int values, uint32_t *began_us);
/* A whole recording as it is, 8192 of the chip's words. That takes many packets. */
const char *radio_record(uint32_t begin_us, uint32_t *words, uint32_t *began_us);
/* Another frequency for a channel, MHz; 0: its own again. It counts from the next radio_tune on. */
const char *radio_lend(int channel, int own_mhz, int mhz);
const char *radio_rate(float *mega);		/* million samples a second on this channel, by the chip's own clock; good to half a percent */

/* What the program or the test provides */
extern uint32_t clock_us(void);
extern void rest_ms(uint32_t ms);
#endif
