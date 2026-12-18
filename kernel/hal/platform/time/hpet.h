/* kernel/hal/platform/time/hpet.h — HPET main counter: calibration reference and fallback clock source (see docs/kernel/scheduler.md). */
#pragma once
#include <stdint.h>

/* Map and start the main counter found in the ACPI HPET table; returns 0 when there is no usable 64-bit HPET. */
int      hpet_initialize(void);
uint64_t hpet_read_counter(void);
/* S3 cleared the enable bit: the main counter runs again (from 0). */
void     hpet_resume(void);
uint64_t hpet_period_femtoseconds(void);   /* length of one counter tick */
