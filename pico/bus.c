/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "bus.h"

#include "hardware/clocks.h"
#include "hardware/dma.h"
#include "hardware/pio.h"
#include "pico/stdlib.h"

#include "cyw43_bus_pio_spi.pio.h"

enum { on_pin = CYW43_DEFAULT_PIN_WL_REG_ON, data_pin = CYW43_DEFAULT_PIN_WL_DATA_OUT, select_pin = CYW43_DEFAULT_PIN_WL_CS,
       clock_pin = CYW43_DEFAULT_PIN_WL_CLOCK };

static const PIO pio = pio0;
static uint sm, program, dma_tx, dma_rx;
static uint32_t now_at = 1;		/* the window; 1: unknown */
uint32_t buffer[1 + pad + most / 4 + 1];

void bus_setup(void)
{
	program = pio_add_program(pio, &spi_gap01_sample0_program);
	sm = pio_claim_unused_sm(pio, true);
	dma_tx = dma_claim_unused_channel(true), dma_rx = dma_claim_unused_channel(true);
	pio_sm_config c = spi_gap01_sample0_program_get_default_config(program);
	sm_config_set_clkdiv_int_frac8(&c, 2, 0);
	sm_config_set_out_pins(&c, data_pin, 1);
	sm_config_set_in_pins(&c, data_pin);
	sm_config_set_set_pins(&c, data_pin, 1);
	sm_config_set_sideset(&c, 1, false, false);
	sm_config_set_sideset_pins(&c, clock_pin);
	sm_config_set_in_shift(&c, false, true, 32);
	sm_config_set_out_shift(&c, false, true, 32);
	hw_set_bits(&pio->input_sync_bypass, 1u << data_pin);
	pio_sm_set_config(pio, sm, &c);
	pio_sm_set_consecutive_pindirs(pio, sm, clock_pin, 1, true);
	gpio_set_drive_strength(clock_pin, GPIO_DRIVE_STRENGTH_12MA);
	gpio_set_slew_rate(clock_pin, GPIO_SLEW_RATE_FAST);
	gpio_set_pulls(data_pin, false, true);
	gpio_set_input_hysteresis_enabled(data_pin, true);
	gpio_init(on_pin), gpio_set_dir(on_pin, GPIO_OUT);
	gpio_init(select_pin), gpio_put(select_pin, true), gpio_set_dir(select_pin, GPIO_OUT);
}

/* Sends words, then takes the answer's */
static void transfer(const uint32_t *tx, uint words, uint32_t *rx, uint answer)
{
	gpio_set_function(data_pin, GPIO_FUNC_PIO0);
	gpio_set_function(clock_pin, GPIO_FUNC_PIO0);
	gpio_pull_down(clock_pin);
	gpio_put(select_pin, false);
	pio_sm_set_enabled(pio, sm, false);
	pio_sm_set_wrap(pio, sm, program, program + (answer ? spi_gap01_sample0_offset_end : spi_gap01_sample0_offset_lp1_end) - 1);
	pio_sm_clear_fifos(pio, sm);
	pio_sm_set_pindirs_with_mask(pio, sm, 1u << data_pin, 1u << data_pin);
	pio_sm_restart(pio, sm);
	pio_sm_clkdiv_restart(pio, sm);
	pio_sm_put(pio, sm, words * 32 - 1);
	pio_sm_exec(pio, sm, pio_encode_out(pio_x, 32));
	pio_sm_put(pio, sm, answer ? answer * 32 - 1 : 0);
	pio_sm_exec(pio, sm, pio_encode_out(pio_y, 32));
	pio_sm_exec(pio, sm, pio_encode_jmp(program));
	dma_channel_config c = dma_channel_get_default_config(dma_tx);
	channel_config_set_bswap(&c, true);
	channel_config_set_dreq(&c, pio_get_dreq(pio, sm, true));
	dma_channel_configure(dma_tx, &c, &pio->txf[sm], tx, words, true);
	if (answer) {
		c = dma_channel_get_default_config(dma_rx);
		channel_config_set_bswap(&c, true);
		channel_config_set_dreq(&c, pio_get_dreq(pio, sm, false));
		channel_config_set_write_increment(&c, true);
		channel_config_set_read_increment(&c, false);
		dma_channel_configure(dma_rx, &c, rx, &pio->rxf[sm], answer, true);
	}
	pio_sm_set_enabled(pio, sm, true);
	dma_channel_wait_for_finish_blocking(dma_tx);
	if (answer) dma_channel_wait_for_finish_blocking(dma_rx);
	else {
		const uint32_t stalled = 1u << (PIO_FDEBUG_TXSTALL_LSB + sm);	/* all bits are out */
		pio->fdebug = stalled;
		while (!(pio->fdebug & stalled)) tight_loop_contents();
		pio_sm_set_enabled(pio, sm, false);
		pio_sm_set_consecutive_pindirs(pio, sm, data_pin, 1, false);
	}
	pio_sm_exec(pio, sm, pio_encode_mov(pio_pins, pio_null));
	gpio_put(select_pin, true);
	busy_wait_at_least_cycles(13);		/* 100 ns */
}

static uint32_t command(bool write, uint function, uint32_t address, uint bytes)
{
	return (uint32_t)write << 31 | 1u << 30 | function << 28 | (address & 0x1ffff) << 11 | (bytes & 0x7ff);
}

uint32_t get(uint function, uint32_t address, uint bytes)
{
	uint32_t c = command(false, function, address, bytes), in[pad + 1];
	const uint skip = function == inside ? pad : 0;
	transfer(&c, 1, in, skip + 1);
	return in[skip];
}

void put(uint function, uint32_t address, uint bytes, uint32_t value)
{
	const uint32_t out[2] = {command(true, function, address, bytes), value};
	transfer(out, 2, NULL, 0);
}

static void look_at(uint32_t address)
{
	for (int i = 0; i < 3; i++) {
		const uint32_t part = address >> (8 + 8 * i) & (i ? 0xff : 0x80);
		if (now_at == 1 || part != (now_at >> (8 + 8 * i) & (i ? 0xff : 0x80))) put(inside, (uint32_t)window + (uint32_t)i, 1, part);
	}
	now_at = address & ~0x7fffu;
}

void inside_read(uint32_t address, uint bytes)
{
	look_at(address);
	const uint32_t c = command(false, inside, (address & 0x7fff) | 0x8000, bytes);
	transfer(&c, 1, buffer, pad + (bytes + 3) / 4);
}

void inside_write(uint32_t address, uint bytes)
{
	look_at(address);
	buffer[0] = command(true, inside, (address & 0x7fff) | 0x8000, bytes);
	transfer(buffer, 1 + (bytes + 3) / 4, NULL, 0);
}

static uint32_t halves(uint32_t x) { return x >> 16 | x << 16; }

int chip_on(bool on)
{
	now_at = 1;
	/* While the chip starts, the data line tells it which bus it is on: low for this one */
	gpio_init(data_pin), gpio_set_dir(data_pin, GPIO_OUT);
	gpio_put(select_pin, true);
	gpio_put(on_pin, false);
	sleep_ms(20);
	if (!on) return ok;
	gpio_put(on_pin, true);
	sleep_ms(250);
	/* It wakes up with words of 16 bits: both halves change places until it is told */
	uint32_t c = __builtin_bswap32(halves(command(false, bus, bus_test, 4))), in = 0;
	for (int i = 0; i < 50; i++, sleep_ms(1)) {
		transfer(&c, 1, &in, 1);
		if (__builtin_bswap32(halves(in)) == 0xfeedbead) break;
	}
	if (__builtin_bswap32(halves(in)) != 0xfeedbead) return no_chip;
	/* 32-bit words, first byte first, fast, interrupt line high, awake; delay 4; interrupts with the status */
	const uint32_t out[2] = {__builtin_bswap32(halves(command(true, bus, bus_control, 4))), __builtin_bswap32(halves(0x000204b3))};
	transfer(out, 2, NULL, 0);
	if (get(bus, bus_test, 4) != 0xfeedbead) return no_chip;
	put(bus, bus_delay_inside, 1, 4 * pad);
	put(bus, bus_interrupt, 2, get(bus, bus_interrupt, 2));
	return ok;
}

bool wait_for(uint function, uint32_t address, uint bytes, uint32_t bit, uint32_t us)
{
	const absolute_time_t end = make_timeout_time_us(us);
	while (!(get(function, address, bytes) & bit)) if (time_reached(end)) return false;
	return true;
}

int packet_send(uint bytes)
{
	if (!wait_for(bus, bus_status, 4, 0x20, 100000)) return timed_out;
	buffer[0] = command(true, packets, 0, bytes);
	transfer(buffer, 1 + (bytes + 3) / 4, NULL, 0);
	return ok;
}

int packet_get(uint32_t us, uint *bytes)
{
	const absolute_time_t end = make_timeout_time_us(us);
	uint32_t status;
	while (status = get(bus, bus_status, 4), status == 0xffffffff || !(status & 0x100)) if (time_reached(end)) return timed_out;
	*bytes = status >> 9 & 0x7ff;
	if (!*bytes || status & 2) {		/* underflow */
		put(inside, frame_control, 1, 1);
		return bad_packet;
	}
	const uint32_t c = command(false, packets, 0, *bytes);
	transfer(&c, 1, buffer, (*bytes + 3) / 4);
	return ok;
}
