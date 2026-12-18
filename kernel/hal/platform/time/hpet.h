/* kernel/hal/platform/time/hpet.h — HPET main counter: calibration reference and fallback clock source (see docs/kernel/scheduler.md). */
#pragma once
#include <stdint.h>

/* Map and start the main counter found in the ACPI HPET table; returns 0 when there is no usable 64-bit HPET. */
int      hpet_initialize(void);
uint64_t hpet_read_counter(void);
uint64_t hpet_period_femtoseconds(void);   /* length of one counter tick */
