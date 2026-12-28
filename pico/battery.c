/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* A scan has no time to wait for an I2C bus. So the timer only leaves its questions with the Pico's I2C unit, and finds the answers there the next time.
 *
 * The INA219 sees the voltage across 10 mOhm in steps of 10 uV: 1 mA. By its data sheet it can be off by 0.1 mV, which is 10 mA, though most are off by a tenth
 * of that. That is good enough for a scan. What the Pico takes asleep is worth something only if the board shows no current when none flows: on USB with a full
 * battery. */
#include "battery.h"

#include "hardware/gpio.h"
#include "hardware/i2c.h"
#include "hardware/sync.h"
#include "pico/stdlib.h"

enum { sda = 2, scl = 3, address = 0x43, settings = 0, shunt = 1, bus = 2, long_enough_us = 2000 };
/* 16 V, +-40 mV, means of 128 for both, on and on: a new pair every 136 ms. Or switched off. */
enum { fresh = 0x399f, measuring = 0x07ff, resting = 0x07f8 };

static bool there, on;
static int skip, count, sum_mv, sum_ma;		/* only with the interrupts off, or from the timer */

static bool set(uint16_t value)
{
	const uint8_t out[3] = {settings, (uint8_t)(value >> 8), (uint8_t)value};
	return i2c_write_timeout_us(i2c1, address, out, 3, false, long_enough_us) == 3;
}

void battery_open(void)
{
	i2c_init(i2c1, 100000);
	gpio_set_function(sda, GPIO_FUNC_I2C), gpio_set_function(scl, GPIO_FUNC_I2C);
	gpio_pull_up(sda), gpio_pull_up(scl);
	/* Asks before it sets anything: something else may be on these pins */
	const uint8_t which = settings;
	uint8_t in[2] = {0, 0};
	there = i2c_write_timeout_us(i2c1, address, &which, 1, true, long_enough_us) == 1 && i2c_read_timeout_us(i2c1, address, in, 2, false, long_enough_us) == 2;
	const int is = in[0] << 8 | in[1];
	there = there && (is == fresh || is == measuring || is == resting) && set(resting);
	if (!there) i2c_deinit(i2c1), gpio_deinit(sda), gpio_deinit(scl);
}

static void ask(void)
{
	i2c_hw_t *const hw = i2c_get_hw(i2c1);
	for (int which = shunt; which <= bus; which++) {
		hw->data_cmd = (uint32_t)which;
		hw->data_cmd = I2C_IC_DATA_CMD_RESTART_BITS | I2C_IC_DATA_CMD_CMD_BITS;
		hw->data_cmd = I2C_IC_DATA_CMD_STOP_BITS | I2C_IC_DATA_CMD_CMD_BITS;
	}
}

/* What has come since; anything but four bytes is thrown away */
static bool take(int *mv, int *ma)
{
	i2c_hw_t *const hw = i2c_get_hw(i2c1);
	uint8_t in[4] = {0};
	int n = 0;
	for (; hw->rxflr; n++) {
		const uint8_t b = (uint8_t)hw->data_cmd;
		if (n < 4) in[n] = b;
	}
	if (hw->raw_intr_stat & I2C_IC_RAW_INTR_STAT_TX_ABRT_BITS) {
		(void)hw->clr_tx_abrt;
		return false;
	}
	*ma = (int16_t)(in[0] << 8 | in[1]);
	*mv = 4 * ((in[2] << 8 | in[3]) >> 3);
	return n == 4;
}

void battery_look(void)
{
	int mv, ma;
	if (!on) return;
	if (take(&mv, &ma)) {
		if (skip) skip--;
		else sum_mv += mv, sum_ma += ma, count++;
	}
	ask();
}

static void change(bool to)
{
	const uint32_t state = save_and_disable_interrupts();
	/* What the timer has asked for is done in a millisecond */
	const uint32_t since = time_us_32();
	while ((i2c_get_hw(i2c1)->status & (I2C_IC_STATUS_ACTIVITY_BITS | I2C_IC_STATUS_TFE_BITS)) != I2C_IC_STATUS_TFE_BITS && time_us_32() - since < long_enough_us)
		tight_loop_contents();
	int mv, ma;
	take(&mv, &ma);
	on = set(to ? measuring : resting) && to;
	if (to) skip = 1, count = sum_mv = sum_ma = 0;	/* the first answer may still be from the last time */
	restore_interrupts(state);
}

void battery_begin(void) { if (there) change(true); }

bool battery_end(int *mv, int *tenth_ma)
{
	if (!there) return false;
	change(false);
	if (!count) return false;
	*mv = sum_mv / count, *tenth_ma = 10 * sum_ma / count;
	return true;
}

void battery_rest(void) { if (there) set(measuring); }		/* takes 1 mA itself, which counts */

bool battery_rested(int *mv, int *tenth_ma)
{
	uint8_t in[2][2] = {{0}};
	bool ok = there;
	for (int k = 0; k < 2 && ok; k++) {
		const uint8_t which = k ? bus : shunt;
		ok = i2c_write_timeout_us(i2c1, address, &which, 1, true, long_enough_us) == 1 && i2c_read_timeout_us(i2c1, address, in[k], 2, false, long_enough_us) == 2;
	}
	if (there) set(resting);
	*tenth_ma = 10 * (int16_t)(in[0][0] << 8 | in[0][1]), *mv = 4 * ((in[1][0] << 8 | in[1][1]) >> 3);
	return ok;
}
