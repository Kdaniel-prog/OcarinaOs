/* kernel/hal/platform/time/pit.h — 8254 PIT channel 0, used only to calibrate the TSC and the LAPIC timer at boot. */
#pragma once
#include <stdint.h>

void     pit_initialize(uint32_t frequency_hz);
uint64_t pit_period_nanoseconds(void);   /* exact period after rounding the divisor */
