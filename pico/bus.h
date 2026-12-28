/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* The Pico W's Wi-Fi chip (CYW43439) on its bus: power, registers, memory and packets.
 *
 * It hangs on one data line, one clock and one select line ("gSPI"). A command word says: write or read, whether the address counts up,
 * which of three functions (0: the bus itself, 1: the chip's inside through a window of 32 KB, 2: packets), address, length. */
#ifndef PICO_BUS_H
#define PICO_BUS_H
#include <stdbool.h>
#include <stdint.h>

enum { ok, bad_request, no_chip, timed_out, bad_packet };	/* errors */
enum { bus, inside, packets };		/* the chip's functions */
enum { bus_control = 0, bus_interrupt = 4, bus_status = 8, bus_test = 0x14, bus_delay_inside = 0x1d, window = 0x1000a, frame_control = 0x1000d };
enum { most = 2048, chunk = 64, pad = 4 };	/* bytes of a packet; bytes at once from inside; words that the chip needs to answer from there */

extern uint32_t buffer[1 + pad + most / 4 + 1];

void bus_setup(void);
int chip_on(bool on);
uint32_t get(unsigned function, uint32_t address, unsigned bytes);
void put(unsigned function, uint32_t address, unsigned bytes, uint32_t value);
bool wait_for(unsigned function, uint32_t address, unsigned bytes, uint32_t bit, uint32_t us);
/* bytes: up to chunk, not across a 32 KB window's end. buffer: a free word before the data to write; pad words before those read */
void inside_read(uint32_t address, unsigned bytes);
void inside_write(uint32_t address, unsigned bytes);
/* A packet to send stands in the buffer after a free word, one received from its begin on */
int packet_send(unsigned bytes);
int packet_get(uint32_t us, unsigned *bytes);
#endif
