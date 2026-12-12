/* hal/platform/system_timer.h — the 100 Hz system tick: PIT for calibration, then the LAPIC timer (see docs/drivers/platform.md). */
#pragma once
#include <stdint.h>

#define SYSTEM_TIMER_FREQUENCY_HZ 100

extern volatile uint64_t tick_count;

/* Needs the IOAPIC and the bootstrap LAPIC; briefly enables interrupts to calibrate. */
void system_timer_initialize(void);
