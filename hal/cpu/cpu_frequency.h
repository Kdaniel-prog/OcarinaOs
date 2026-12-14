/* hal/cpu/cpu_frequency.h — CPU performance control through Intel HWP or AMD CPPC (see docs/scheduler.md, "CPU frequency"). */
#pragma once

/* Thread context, after SMP: hands the clock to the hardware governor on every CPU. */
void cpu_frequency_initialize(void);
/* /sys/devices/system/cpu/cpufreq/policyN and the cpuN/cpufreq links; after sysfs_initialize. */
void cpu_frequency_sysfs_initialize(void);
/* AC adapter events: the energy preference follows the power source, like power-profiles-daemon's balanced profile. */
void cpu_frequency_power_source_changed(int on_battery);
