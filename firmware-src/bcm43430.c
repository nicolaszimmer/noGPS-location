/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* New code for the BCM43430A1's manufacturing firmware (7.45.98.120 WLTEST), the Wi-Fi chip of the Zero W, the 3B and some Zero 2 W.
 * capture() takes the place of the firmware's own (0x32f44, 418 bytes), the rest that of three commands which are not used and
 * answer "unsupported" then (0x28448, 174 bytes). firmware-src/build.sh compiles this file; pi5scan/bcm43430.py holds the result.
 *
 * capture(): the original answers with all samples at once, 2048 at most. This one fills the whole sample memory (8192 words), and a
 * request reads any 2048 of them. It can wait for a given time of the chip's microsecond clock, and notes when the recording began and
 * ended.
 * The guards: on this chip every change of channel ends with a calibration that plays test tones. On all channels but 1, whose
 * frequency is the normal one, only its receiving part runs (what the firmware itself does when it visits a channel briefly: the
 * receiver's DC offset), and nothing else can start a tone either.
 *
 * With CYW43439 defined: the same for the Pico W's chip (7.95.88 WLTEST), a close relative. There all of it fits in the place of the firmware's
 * own capture (0x151d8, 860 bytes), and pi5scan/cyw43439.py switches the test tones off with two changed instructions, on every channel. */
#include <stdint.h>

#ifdef CYW43439
enum { mac_at = 68, most = 340 };		/* where the PHY's structure names the MAC's registers; words that fit in an answer */
#else
enum { mac_at = 252, most = 2048 };
#endif

/* The firmware's own functions; build.sh puts these names at their addresses. */
extern uint16_t phy_read(uint8_t *pi, uint32_t reg);
extern void phy_write(uint8_t *pi, uint32_t reg, uint32_t value);
extern void phy_mod(uint8_t *pi, uint32_t reg, uint32_t mask, uint32_t value);
extern void rx_registers(uint8_t *pi);
extern void coexistence_off(uint8_t *pi);
extern void calibrate(uint8_t *pi, uint32_t what);
extern void mac_suspend(uint32_t wlc);
extern void mac_enable(uint32_t wlc);
extern void ram_pointer(uint32_t wlc, uint32_t address);
extern uint32_t ram_read(uint32_t wlc);
#ifdef CYW43439
static uint16_t radio_read(uint8_t *pi, uint32_t reg)
{
	volatile uint16_t *mac = *(volatile uint16_t **)(pi + mac_at);
	mac[0x3d8 / 2] = (uint16_t)reg;
	return mac[0x3da / 2];
}
#else
extern uint16_t radio_read(uint8_t *pi, uint32_t reg);
#endif

enum { samples, memory, phy_registers, radio_registers, narrow };

struct request {		/* wl_samplecollect_args; what the names say is Broadcom's use of the fields */
	uint8_t coll_us, pad[3];
	uint32_t cores;		/* the microsecond to begin at, 0: now */
	uint16_t version, length;
	int8_t trigger;		/* what to answer with: see above */
	uint8_t pad2;
	uint16_t timeout, mode, pad3;	/* timeout: us */
	uint32_t pre, post;	/* pre: words to record now, 0: none. post: the first word, address or register to answer with */
	uint8_t gpio_sel, downsamp, be_deaf, agc, filter, trigger_state, select1, select2;
	uint16_t nsamps;	/* words to answer with */
};

#define CLOCK (0x180 / 4)
#define PART(name) __attribute__((section(name), noinline))

/* The microseconds of the last recording's begin and end. The host reads them as memory. */
__attribute__((section(".aux.0times"))) volatile uint32_t times[2] = {1, 1};

#ifdef CYW43439
/* What the last recording holds within 1 MHz around a carrier. post: how far the carrier turns from one sample to the next, 2^32 for a whole
 * turn. The samples are turned back by that and weighted with a triangle, 40 long, every 20 to one of 8 bits each for I and Q (agc: how many
 * bits less, so that they fit). So a whole recording is one packet. Before them the microsecond at which it began. The first is only half. */
__attribute__((section(".aux.3wave"))) const int8_t wave[40] = {	/* the cosine */
	127, 125, 117, 106, 90, 71, 49, 25, 0, -25, -49, -71, -90, -106, -117, -125, -127, -125, -117, -106, -90, -71, -49, -25, 0, 25, 49, 71, 90, 106, 117, 125,
	127, 125, 117, 106, 90, 71, 49, 25};

PART(".aux.2narrow") void narrower(const struct request *r, uint32_t wlc, int8_t *to)
{
	int32_t rise[2] = {0, 0};	/* the triangle's first half, from the samples before */
	uint32_t turn = 1u << 26, at = 0;	/* half a step of the table: the nearest one, not the one below */
	const int8_t *const end = to + 4 * (r->nsamps < most ? r->nsamps : most);
	*(uint32_t *)to = times[0];
	for (to += 4; to < end; to += 2) {
		int32_t i1 = 0, i2 = 0, q1 = 0, q2 = 0;
		for (int k = 20; k; k--, at += 4, turn += r->post) {
			ram_pointer(wlc, at);
			const int32_t v = (int32_t)ram_read(wlc), i = v << 6 >> 19, q = v << 19 >> 19;
			const int8_t *w = wave + (turn >> 27);
			i2 += i1 += i * w[0] - q * w[8];	/* w[8]: minus the sine */
			q2 += q1 += q * w[0] + i * w[8];
		}
		int32_t a = (rise[0] + i2) >> r->agc, b = (rise[1] + q2) >> r->agc;
		rise[0] = 21 * i1 - i2, rise[1] = 21 * q1 - q2;
		__asm__("ssat %0, #8, %0\n ssat %1, #8, %1" : "+r"(a), "+r"(b));
		to[0] = (int8_t)a, to[1] = (int8_t)b;
	}
}
#endif

PART(".aux.1look") void look(uint8_t *pi, const struct request *r, uint32_t *out)
{
	const uint32_t wlc = *(uint32_t *)(*(uint8_t **)(pi + 56) + 16);
#ifdef CYW43439
	if (r->trigger == narrow) return narrower(r, wlc, (int8_t *)out);
#endif
	uint32_t at = r->post;
	for (uint32_t *end = out + (r->nsamps < most ? r->nsamps : most); out < end; at++) {
		uint32_t v;
		if (r->trigger == samples) ram_pointer(wlc, at << 2), v = ram_read(wlc);
		else if (r->trigger == memory) v = *(const uint32_t *)at, at += 3;
		else v = r->trigger == phy_registers ? phy_read(pi, at) : radio_read(pi, at);
		*out++ = v;
	}
}

PART(".capture") int capture(uint8_t *pi, const struct request *r, uint32_t *out)
{
	volatile uint16_t *mac = *(volatile uint16_t **)(pi + mac_at);
	volatile uint32_t *clock = (volatile uint32_t *)mac + CLOCK;
	const uint32_t wlc = *(uint32_t *)(*(uint8_t **)(pi + 56) + 16);
	const int running = *(volatile uint32_t *)((uint8_t *)mac + 288) & 1;

	if (running) mac_suspend(wlc);
	if (r->pre) {
		rx_registers(pi);
		mac[0x552 / 2] = 0;
		mac[0x554 / 2] = (uint16_t)(r->pre - 1);
		const uint32_t old = phy_read(pi, 0x6da);
		coexistence_off(pi);
		phy_mod(pi, 0x6da, 0x2000, 0x2000);
		phy_mod(pi, 0x7d1, 0x303f, r->select2 << 12 | r->select1);
		/* The wait comes before the first of the switches: 0x7d0 starts the recording, not the last one, 0x7d5 */
		if (r->cores) while ((uint32_t)(r->cores - *clock) - 1 < 100000) ;
		mac[0x492 / 2] |= 0x32;
#ifdef CYW43439		/* it has a trigger, too: none */
		phy_write(pi, 0x7d4, 0x8000 | 18);
		phy_mod(pi, 0x7dc, 8, 8);
		for (uint32_t reg = 0x7d6; reg <= 0x7d9; reg++) phy_write(pi, reg, 0);
		phy_mod(pi, 0x7dc, 8, 0);
#else
		phy_write(pi, 0x7d4, 18);
		phy_mod(pi, 0x7dc, 8, 8);
#endif
		times[0] = *clock;
		phy_mod(pi, 0x7d0, 1, 1);
#ifdef CYW43439
		phy_mod(pi, 0x7d0, 2, 2);
		phy_mod(pi, 0x7d0, 2, 0);
#endif
		phy_write(pi, 0x7e9, 0x161);
		phy_mod(pi, 0x7d5, 1, 1);
		while (mac[0x556 / 2] != mac[0x554 / 2] && *clock - times[0] < r->timeout) ;
		times[1] = *clock;
		phy_mod(pi, 0x7d0, 1, 0);
		phy_write(pi, 0x7e9, 0);
		phy_mod(pi, 0x7d5, 1, 0);
		mac[0x492 / 2] &= (uint16_t)~0x32;
		phy_write(pi, 0x6da, old);
	}
	look(pi, r, out);
	if (running) mac_enable(wlc);
	return 0;
}

#ifndef CYW43439
static int normal(const uint8_t *pi) { return pi[266] == 1; }

PART(".aux.2calibrate") void guard_calibrate(uint8_t *pi, uint32_t what)
{
	calibrate(pi, normal(pi) ? what : 16);
}

PART(".aux.3mod") void guard_mod(uint8_t *pi, uint32_t reg, uint32_t mask, uint32_t value)
{
	if (normal(pi)) phy_mod(pi, reg, mask, value);
}

PART(".aux.4write") void guard_write(uint8_t *pi, uint32_t reg, uint32_t value)
{
	if (normal(pi)) phy_write(pi, reg, value);
}
#endif
