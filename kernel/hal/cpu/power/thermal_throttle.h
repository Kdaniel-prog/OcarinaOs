/* kernel/hal/cpu/power/thermal_throttle.h — Intel thermal monitor interrupt: logs and counts clock throttling per CPU (see docs/drivers/platform.md). */
#pragma once
#include <stdint.h>

/* Checks CPUID, takes an interrupt vector and adds cpu<N>/thermal_throttle; returns 0 when the CPU has no thermal monitor. */
int  thermal_throttle_initialize(uint32_t cpu_limit);
/* Programs the calling CPU's LVT thermal entry and threshold interrupts, unless firmware routes them to SMI. */
void thermal_throttle_initialize_current_cpu(void);
