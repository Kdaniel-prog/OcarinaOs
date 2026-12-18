/* kernel/hal/platform/cpu_power/thermal.h — ACPI thermal zones, fans and passive cooling (see docs/drivers/platform.md, "Thermal"). */
#pragma once

/* Reads every thermal zone, applies its trip points once and exposes /sys/class/thermal; after cpu_frequency_initialize(). */
void thermal_initialize(void);
/* Kernel services thread: re-reads the zones whose _TZP or passive sampling period ran out. */
void thermal_poll(void);
