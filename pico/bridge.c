/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* The Pico W's Wi-Fi chip (CYW43439) for a computer on the USB port: power, registers, memory and packets. The computer sends the chip's
 * firmware and does the rest (pi5scan/pico.py), so nothing of the chip's maker is in here or on the Pico's flash.
 *
 * Over USB, all in 32-bit words, little end first. The computer sends: operation, a, b, c, then the data if there are any. The answer: 0 or
 * the error, the number of bytes, then these. An operation that stays incomplete for half a second is forgotten. */
#include "pico/stdio_usb.h"
#include "pico/stdio/driver.h"
#include "pico/stdlib.h"

#include "bus.h"

enum { hello, power, reg_read, reg_write, mem_read, mem_write, packet_out, packet_in, reg_wait };	/* operations */

static bool take(void *to, uint32_t bytes)
{
	absolute_time_t patience = make_timeout_time_ms(500);
	for (uint8_t *p = to; bytes;) {
		const int n = stdio_usb.in_chars((char *)p, (int)MIN(bytes, 4096u));
		if (n > 0) p += n, bytes -= (uint32_t)n, patience = make_timeout_time_ms(500);
		else if (time_reached(patience)) return false;
	}
	return true;
}

static void give(const void *from, uint32_t bytes) { stdio_usb.out_chars(from, (int)bytes); }

static void answer(uint32_t error, const void *data, uint32_t bytes)
{
	const uint32_t head[2] = {error, bytes};
	give(head, sizeof(head));
	if (bytes) give(data, bytes);
}

static void run(uint32_t op, uint32_t a, uint32_t b, uint32_t c)
{
	static const char name[] = "pi5-lte-scan bridge 1";
	const uint function = a >> 28;
	uint32_t value;
	uint bytes = 0;
	switch (op) {
	case hello: return answer(ok, name, sizeof(name) - 1);
	case power: return answer((uint32_t)chip_on(a), NULL, 0);
	case reg_read: value = get(function, a, b); return answer(ok, &value, 4);
	case reg_write: put(function, a, b, c); return answer(ok, NULL, 0);
	case reg_wait: return answer(wait_for(function, a, 4, b, c) ? ok : timed_out, NULL, 0);
	case mem_read:
		if ((a | b) & 3) return answer(bad_request, NULL, 0);
		value = 0, give(&value, 4), give(&b, 4);
		for (uint n; b; a += n, b -= n) n = MIN(b, chunk - a % chunk), inside_read(a, n), give(buffer + pad, n);
		return;
	case mem_write:
		value = (a | b) & 3 ? bad_request : ok;
		for (uint n; b; a += n, b -= n) {
			n = MIN(b, chunk - a % chunk);
			if (!take(buffer + 1, n)) return;
			if (value == ok) inside_write(a, n);
		}
		return answer(value, NULL, 0);
	case packet_out:
		if (!a || a > most) return answer(bad_request, NULL, 0);
		if (take(buffer + 1, a)) answer((uint32_t)packet_send(a), NULL, 0);
		return;
	case packet_in:
		value = (uint32_t)packet_get(a, &bytes);
		return answer(value, buffer, value == ok ? bytes : 0);
	default: return answer(bad_request, NULL, 0);
	}
}

int main(void)
{
	stdio_usb_init();
	bus_setup();
	for (uint32_t request[4];;) if (stdio_usb_connected() && take(request, sizeof(request))) run(request[0], request[1], request[2], request[3]);
}
