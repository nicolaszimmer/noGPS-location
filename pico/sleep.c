/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* The RP2040's SLEEP state (datasheet 2.11.2): the processor waits, and all clocks but the timer's are off. The timer counts the crystal's
 * microseconds, so the time goes on. DORMANT would need less, but nothing could wake it without a clock from outside. */
#include "sleep.h"

#include "hardware/clocks.h"
#include "hardware/irq.h"
#include "hardware/pll.h"
#include "hardware/structs/clocks.h"
#include "hardware/structs/scb.h"
#include "hardware/sync.h"
#include "hardware/timer.h"
#include "pico/runtime_init.h"
#include "pico/stdlib.h"
#include "pico/time.h"

static volatile bool awake;
static void wake(uint alarm) { (void)alarm; awake = true; }

void sleep_deep(uint64_t until_us)
{
	const int alarm = hardware_alarm_claim_unused(false);
	if (alarm < 0) return;
	/* The SDK's own timers would wake it every millisecond */
	const uint others = hardware_alarm_get_irq_num(PICO_TIME_DEFAULT_ALARM_POOL_HARDWARE_ALARM_NUM);
	irq_set_enabled(others, false);
	awake = false;
	hardware_alarm_set_callback((uint)alarm, wake);
	if (!hardware_alarm_set_target((uint)alarm, from_us_since_boot(until_us))) {	/* true: too late */
		/* From the crystal's 12 MHz, which the reference clock and so the timer's microseconds come from all the time */
		clock_configure(clk_sys, CLOCKS_CLK_SYS_CTRL_SRC_VALUE_CLK_REF, 0, XOSC_HZ, XOSC_HZ);
		clock_stop(clk_usb), clock_stop(clk_adc), clock_stop(clk_rtc), clock_stop(clk_peri);
		pll_deinit(pll_sys), pll_deinit(pll_usb);
		const uint32_t en0 = clocks_hw->sleep_en0, en1 = clocks_hw->sleep_en1;
		clocks_hw->sleep_en0 = 0, clocks_hw->sleep_en1 = CLOCKS_SLEEP_EN1_CLK_SYS_TIMER_BITS;
		scb_hw->scr |= M0PLUS_SCR_SLEEPDEEP_BITS;
		/* With the interrupts held back, one that comes between the look and the wait still ends the wait */
		uint32_t state = save_and_disable_interrupts();
		while (!awake) {
			__wfi();
			restore_interrupts(state);
			state = save_and_disable_interrupts();
		}
		restore_interrupts(state);
		scb_hw->scr &= ~M0PLUS_SCR_SLEEPDEEP_BITS;
		clocks_hw->sleep_en0 = en0, clocks_hw->sleep_en1 = en1;
		runtime_init_clocks();
	}
	hardware_alarm_cancel((uint)alarm);
	hardware_alarm_set_callback((uint)alarm, NULL);
	hardware_alarm_unclaim((uint)alarm);
	irq_set_enabled(others, true);
}
