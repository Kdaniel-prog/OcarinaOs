/* kernel/hal/platform/cpu_power/cpu_frequency.h — CPU frequency scaling: per-CPU policies, the schedutil governor, Linux cpufreq sysfs (see docs/drivers/platform.md). */
#pragma once
#include <stdint.h>

#define CPU_FREQUENCY_MAXIMUM_STEPS 16
#define CPU_FREQUENCY_THERMAL_STEPS 10   /* passive cooling steps for drivers without a P-state table */

typedef struct cpu_frequency_policy cpu_frequency_policy_t;

typedef struct {
    const char *name;   /* scaling_driver, as Linux names it */
    /* Runs once on the policy's CPU before the first apply: enable bits, per-CPU capabilities. */
    void (*setup_current_cpu)(cpu_frequency_policy_t *policy);
    /* Runs on the policy's CPU with interrupts off: programs a frequency that cpu_frequency_resolve returned. */
    void (*apply)(cpu_frequency_policy_t *policy, uint32_t frequency_khz);
} cpu_frequency_driver_t;

typedef struct {
    uint32_t frequency_khz;
    uint64_t control;   /* _PSS Control value */
} cpu_frequency_step_t;

typedef enum { GOVERNOR_SCHEDUTIL, GOVERNOR_PERFORMANCE, GOVERNOR_POWERSAVE, GOVERNOR_COUNT } cpu_frequency_governor_t;

/* One policy per CPU (no shared domains, see docs/drivers/platform.md). Frequencies in kHz like Linux sysfs. */
struct cpu_frequency_policy {
    uint32_t cpu;
    const cpu_frequency_driver_t *driver;
    cpu_frequency_governor_t governor;
    uint32_t minimum_khz, maximum_khz;              // cpuinfo_min_freq / cpuinfo_max_freq
    uint32_t user_minimum_khz, user_maximum_khz;    // scaling_min_freq / scaling_max_freq as written
    uint32_t platform_maximum_khz;                  // ACPI _PPC limit
    uint32_t thermal_step;                          // passive cooling steps below the maximum
    uint32_t current_khz;
    uint32_t transition_latency_nanoseconds;
    uint64_t last_change;                           // monotonic nanoseconds of the last governor decision
    volatile uint32_t limits_changed;               // the next scheduler event re-evaluates even inside the rate limit
    volatile uint32_t setup_pending;                // driver->setup_current_cpu has not run yet
    cpu_frequency_step_t steps[CPU_FREQUENCY_MAXIMUM_STEPS];   // discrete drivers, ascending
    uint32_t step_count;
    uint32_t lowest_performance, highest_performance;          // continuous drivers (HWP, CPPC)
    uint32_t nominal_performance, nominal_khz;                 // khz = performance * nominal_khz / nominal_performance
    uint8_t  energy_preference_supported;                      // the request MSR has an energy performance preference field
    uint8_t  energy_preferences[2];                            // its value on AC (balance_performance) and on battery (balance_power)
    volatile uint32_t on_battery;
};

/* Probes HWP, amd-pstate, ACPI _CPC, then _PSS; creates /sys/devices/system/cpu/cpufreq and hooks the scheduler. */
void     cpu_frequency_initialize(void);
/* Boot self-test: schedutil against a fake driver and synthetic utilization; prints the result. */
void     cpu_frequency_self_test(void);
/* After a system sleep: every CPU runs its driver setup again and programs its frequency at the next scheduler event. */
void     cpu_frequency_resume(void);
/* Passive cooling: direction > 0 lowers cpu's maximum one step, < 0 raises it; returns the steps now applied. */
uint32_t cpu_frequency_thermal_adjust(uint32_t cpu, int direction);
/* A limit changed (_PPC, thermal): the CPU re-evaluates at its next scheduler event, which this requests. */
void     cpu_frequency_limits_changed(uint32_t cpu);

/* The power source changed (an AC adapter event): CPUs with an energy preference field re-evaluate with the matching value. */
void     cpu_frequency_power_source_changed(int on_battery);

/* Between the core and the drivers. */
uint32_t cpu_frequency_resolve(const cpu_frequency_policy_t *policy, uint32_t target_khz);
uint32_t cpu_frequency_performance(const cpu_frequency_policy_t *policy, uint32_t frequency_khz);
uint32_t cpu_frequency_effective_maximum(const cpu_frequency_policy_t *policy);
/* Fills every online CPU's policy for the first driver that works; NULL when none does. */
const cpu_frequency_driver_t *cpu_frequency_driver_probe(cpu_frequency_policy_t *policies, uint32_t cpu_count);
