/* hal/platform/cpu_frequency.c — cpufreq core: schedutil on scheduler events only (no polling), limits, Linux sysfs (see docs/drivers/platform.md). */
#include "cpu_frequency.h"
#include "serial.h"
#include "cpu/per_cpu.h"
#include "cpu/thermal_throttle.h"
#include "sched/sched.h"
#include "sched/utilization.h"
#include "vfs/sysfs.h"

#define RATE_LIMIT_DEFAULT_NANOSECONDS  1000000ULL   /* drivers without a transition latency */
#define RATE_LIMIT_MAXIMUM_NANOSECONDS  2000000ULL
#define LATENCY_MULTIPLIER              1000         /* Linux: re-evaluate at most every 1000 transition latencies */
#define KILOHERTZ_PER_MEGAHERTZ         1000
#define ERROR_INVALID_ARGUMENT          (-22)
#define CPUFREQ_DIRECTORY               "/sys/devices/system/cpu/cpufreq/policy"
#define CPU_DIRECTORY                   "/sys/devices/system/cpu/cpu"

static cpu_frequency_policy_t policies[SMP_MAXIMUM_CPUS];
static const char *const governor_names[GOVERNOR_COUNT] = { "schedutil", "performance", "powersave" };

static uint32_t minimum_of(uint32_t first, uint32_t second) { return first < second ? first : second; }

static uint32_t frequency_of_performance(const cpu_frequency_policy_t *policy, uint32_t performance) {
    return (uint32_t)((uint64_t)performance * policy->nominal_khz / policy->nominal_performance);
}

/* Lowest performance level that reaches frequency_khz (rounded up). */
uint32_t cpu_frequency_performance(const cpu_frequency_policy_t *policy, uint32_t frequency_khz) {
    return (uint32_t)(((uint64_t)frequency_khz * policy->nominal_performance + policy->nominal_khz - 1) / policy->nominal_khz);
}

static uint32_t thermal_maximum(const cpu_frequency_policy_t *policy) {
    if (policy->step_count) {
        uint32_t top = policy->step_count - 1;
        return policy->steps[policy->thermal_step > top ? 0 : top - policy->thermal_step].frequency_khz;
    }
    uint32_t step_size = (policy->maximum_khz - policy->minimum_khz) / CPU_FREQUENCY_THERMAL_STEPS;
    return policy->maximum_khz - minimum_of(policy->thermal_step, CPU_FREQUENCY_THERMAL_STEPS) * step_size;
}

uint32_t cpu_frequency_effective_maximum(const cpu_frequency_policy_t *policy) {
    uint32_t maximum = minimum_of(minimum_of(policy->user_maximum_khz, policy->platform_maximum_khz), thermal_maximum(policy));
    return maximum < policy->minimum_khz ? policy->minimum_khz : maximum;
}

static uint32_t effective_minimum(const cpu_frequency_policy_t *policy) {
    uint32_t minimum = policy->user_minimum_khz > policy->minimum_khz ? policy->user_minimum_khz : policy->minimum_khz;
    return minimum_of(minimum, cpu_frequency_effective_maximum(policy));
}

/* Lowest supported frequency at or above the target inside the limits (Linux CPUFREQ_RELATION_L). */
uint32_t cpu_frequency_resolve(const cpu_frequency_policy_t *policy, uint32_t target_khz) {
    uint32_t maximum = cpu_frequency_effective_maximum(policy), minimum = effective_minimum(policy);
    uint32_t target = target_khz > maximum ? maximum : target_khz < minimum ? minimum : target_khz;
    if (!policy->step_count) {
        uint32_t performance = cpu_frequency_performance(policy, target);
        uint32_t ceiling = (uint32_t)((uint64_t)maximum * policy->nominal_performance / policy->nominal_khz);
        performance = minimum_of(minimum_of(performance, ceiling), policy->highest_performance);
        if (performance < policy->lowest_performance) performance = policy->lowest_performance;
        return frequency_of_performance(policy, performance);
    }
    uint32_t chosen = policy->steps[0].frequency_khz;
    for (uint32_t index = 0; index < policy->step_count && policy->steps[index].frequency_khz <= maximum; index++) {
        chosen = policy->steps[index].frequency_khz;
        if (chosen >= target) break;
    }
    return chosen;
}

/* schedutil without frequency invariance: 1.25 x the current frequency x utilization (Linux get_next_freq). */
static uint32_t governor_target(const cpu_frequency_policy_t *policy, uint32_t utilization) {
    if (policy->governor == GOVERNOR_PERFORMANCE) return policy->maximum_khz;
    if (policy->governor == GOVERNOR_POWERSAVE) return 0;
    uint64_t reference = policy->current_khz ? policy->current_khz : policy->maximum_khz;
    return (uint32_t)((reference + reference / 4) * utilization / UTILIZATION_SCALE);
}

static uint64_t rate_limit(const cpu_frequency_policy_t *policy) {
    if (!policy->transition_latency_nanoseconds) return RATE_LIMIT_DEFAULT_NANOSECONDS;
    uint64_t limit = (uint64_t)policy->transition_latency_nanoseconds * LATENCY_MULTIPLIER;
    return limit > RATE_LIMIT_MAXIMUM_NANOSECONDS ? RATE_LIMIT_MAXIMUM_NANOSECONDS : limit;
}

static void policy_event(cpu_frequency_policy_t *policy, uint32_t utilization, uint64_t now) {
    int forced = policy->limits_changed && __atomic_exchange_n(&policy->limits_changed, 0, __ATOMIC_ACQ_REL);
    if (!forced && now - policy->last_change < rate_limit(policy)) return;
    policy->last_change = now;
    uint32_t frequency = cpu_frequency_resolve(policy, governor_target(policy, utilization));
    if (frequency == policy->current_khz) return;
    policy->driver->apply(policy, frequency);
    policy->current_khz = frequency;
}

/* The scheduler's utilization hook: per-CPU setup on first use, then the governor decision on this CPU. */
static void governor_hook(uint32_t cpu, uint32_t utilization, uint64_t now) {
    if (cpu >= SMP_MAXIMUM_CPUS) return;
    cpu_frequency_policy_t *policy = &policies[cpu];
    if (policy->setup_pending) {
        policy->setup_pending = 0;
        if (policy->driver && policy->driver->setup_current_cpu) policy->driver->setup_current_cpu(policy);
        thermal_throttle_initialize_current_cpu();
    }
    if (policy->driver) policy_event(policy, utilization, now);
}

void cpu_frequency_limits_changed(uint32_t cpu) {
    __atomic_store_n(&policies[cpu].limits_changed, 1, __ATOMIC_RELEASE);
    sched_request_reschedule(cpu);
}

uint32_t cpu_frequency_thermal_adjust(uint32_t cpu, int direction) {
    if (cpu >= SMP_MAXIMUM_CPUS || !policies[cpu].driver) return 0;
    cpu_frequency_policy_t *policy = &policies[cpu];
    uint32_t deepest = policy->step_count ? policy->step_count - 1 : CPU_FREQUENCY_THERMAL_STEPS;
    if (direction > 0 && policy->thermal_step < deepest) policy->thermal_step++;
    if (direction < 0 && policy->thermal_step) policy->thermal_step--;
    cpu_frequency_limits_changed(cpu);
    return policy->thermal_step;
}

/* ── /sys/devices/system/cpu/cpufreq/policy<N> ─────────────────────────── */

static uint64_t show_cpu(void *object, char *buffer, uint64_t capacity) {
    return sysfs_show_decimal(buffer, capacity, ((cpu_frequency_policy_t *)object)->cpu);
}
static uint64_t show_hardware_minimum(void *object, char *buffer, uint64_t capacity) {
    return sysfs_show_decimal(buffer, capacity, ((cpu_frequency_policy_t *)object)->minimum_khz);
}
static uint64_t show_hardware_maximum(void *object, char *buffer, uint64_t capacity) {
    return sysfs_show_decimal(buffer, capacity, ((cpu_frequency_policy_t *)object)->maximum_khz);
}
static uint64_t show_transition_latency(void *object, char *buffer, uint64_t capacity) {
    return sysfs_show_decimal(buffer, capacity, ((cpu_frequency_policy_t *)object)->transition_latency_nanoseconds);
}
static uint64_t show_driver(void *object, char *buffer, uint64_t capacity) {
    return sysfs_show_text(buffer, capacity, ((cpu_frequency_policy_t *)object)->driver->name);
}
static uint64_t show_governor(void *object, char *buffer, uint64_t capacity) {
    return sysfs_show_text(buffer, capacity, governor_names[((cpu_frequency_policy_t *)object)->governor]);
}
static uint64_t show_available_governors(void *object, char *buffer, uint64_t capacity) {
    (void)object;
    return sysfs_show_text(buffer, capacity, "schedutil performance powersave");
}
static uint64_t show_current(void *object, char *buffer, uint64_t capacity) {
    return sysfs_show_decimal(buffer, capacity, ((cpu_frequency_policy_t *)object)->current_khz);
}
static uint64_t show_minimum(void *object, char *buffer, uint64_t capacity) {
    return sysfs_show_decimal(buffer, capacity, effective_minimum(object));
}
static uint64_t show_maximum(void *object, char *buffer, uint64_t capacity) {
    return sysfs_show_decimal(buffer, capacity, cpu_frequency_effective_maximum(object));
}

/* Highest first, each followed by a space, like Linux's scaling_available_frequencies. */
static uint64_t show_available_frequencies(void *object, char *buffer, uint64_t capacity) {
    const cpu_frequency_policy_t *policy = object;
    uint64_t length = 0;
    for (uint32_t index = policy->step_count; index-- > 0 && length + 1 < capacity;) {
        length += sysfs_show_decimal(buffer + length, capacity - length, policy->steps[index].frequency_khz);
        buffer[length - 1] = ' ';
    }
    return length + sysfs_show_text(buffer + length, capacity - length, "");
}

static int64_t store_limit(cpu_frequency_policy_t *policy, uint32_t *limit, const char *text, uint64_t length) {
    uint64_t value;
    if (!sysfs_parse_decimal(text, &value) || value > UINT32_MAX) return ERROR_INVALID_ARGUMENT;
    *limit = (uint32_t)value;
    cpu_frequency_limits_changed(policy->cpu);
    return (int64_t)length;
}
static int64_t store_minimum(void *object, const char *text, uint64_t length) {
    return store_limit(object, &((cpu_frequency_policy_t *)object)->user_minimum_khz, text, length);
}
static int64_t store_maximum(void *object, const char *text, uint64_t length) {
    return store_limit(object, &((cpu_frequency_policy_t *)object)->user_maximum_khz, text, length);
}

static int line_equals(const char *line, const char *name) {
    while (*name && *line == *name) { line++; name++; }
    return !*name && (!*line || (*line == '\n' && !line[1]));
}

static int64_t store_governor(void *object, const char *text, uint64_t length) {
    cpu_frequency_policy_t *policy = object;
    for (int governor = 0; governor < GOVERNOR_COUNT; governor++) {
        if (!line_equals(text, governor_names[governor])) continue;
        policy->governor = (cpu_frequency_governor_t)governor;
        cpu_frequency_limits_changed(policy->cpu);
        return (int64_t)length;
    }
    return ERROR_INVALID_ARGUMENT;
}

typedef struct {
    const char                  *name;
    sysfs_attribute_operations_t operations;
} policy_attribute_t;

static const policy_attribute_t policy_attributes[] = {
    { "affected_cpus", { show_cpu, NULL } },
    { "related_cpus", { show_cpu, NULL } },
    { "cpuinfo_min_freq", { show_hardware_minimum, NULL } },
    { "cpuinfo_max_freq", { show_hardware_maximum, NULL } },
    { "cpuinfo_transition_latency", { show_transition_latency, NULL } },
    { "scaling_driver", { show_driver, NULL } },
    { "scaling_governor", { show_governor, store_governor } },
    { "scaling_available_governors", { show_available_governors, NULL } },
    { "scaling_cur_freq", { show_current, NULL } },
    { "scaling_min_freq", { show_minimum, store_minimum } },
    { "scaling_max_freq", { show_maximum, store_maximum } },
};
static const sysfs_attribute_operations_t available_frequencies_operations = { show_available_frequencies, NULL };

static void policy_sysfs_add(cpu_frequency_policy_t *policy) {
    char policy_path[SYSFS_PATH_MAX], cpu_path[SYSFS_PATH_MAX];
    sysfs_numbered_path(policy_path, CPUFREQ_DIRECTORY, policy->cpu, "");
    sysfs_numbered_path(cpu_path, CPU_DIRECTORY, policy->cpu, "");
    vnode_t *directory = sysfs_directory(policy_path);
    for (uint32_t index = 0; index < sizeof(policy_attributes) / sizeof(policy_attributes[0]); index++)
        sysfs_attribute_add(directory, policy_attributes[index].name, &policy_attributes[index].operations, policy);
    if (policy->step_count) sysfs_attribute_add(directory, "scaling_available_frequencies", &available_frequencies_operations, policy);
    sysfs_link_add(sysfs_directory(cpu_path), "cpufreq", policy_path);
}

/* ── Initialization ───────────────────────────────────────────────────── */

static uint32_t online_cpu_limit(void) {
    uint64_t mask = per_cpu_online_mask;
    return mask ? 64 - (uint32_t)__builtin_clzll(mask) : 0;
}

static void policy_start(cpu_frequency_policy_t *policy, const cpu_frequency_driver_t *driver) {
    policy->driver = driver;
    policy->governor = GOVERNOR_SCHEDUTIL;
    policy->user_minimum_khz = policy->minimum_khz;
    policy->user_maximum_khz = policy->maximum_khz;
    if (!policy->platform_maximum_khz) policy->platform_maximum_khz = policy->maximum_khz;
    policy->limits_changed = 1;
    policy_sysfs_add(policy);
}

static void report_driver(const cpu_frequency_driver_t *driver, uint32_t managed_count) {
    serial_puts("[CPUFREQ] ");
    serial_puts(driver->name);
    serial_puts(": ");
    serial_put_decimal(managed_count);
    serial_puts(" CPUs, ");
    serial_put_decimal(policies[0].minimum_khz / KILOHERTZ_PER_MEGAHERTZ);
    serial_puts("-");
    serial_put_decimal(policies[0].maximum_khz / KILOHERTZ_PER_MEGAHERTZ);
    serial_puts(" MHz, governor schedutil\n");
}

void cpu_frequency_initialize(void) {
    uint32_t cpu_limit = online_cpu_limit(), managed_count = 0;
    for (uint32_t cpu = 0; cpu < cpu_limit; cpu++) policies[cpu].cpu = cpu;
    const cpu_frequency_driver_t *driver = cpu_frequency_driver_probe(policies, cpu_limit);
    for (uint32_t cpu = 0; driver && cpu < cpu_limit; cpu++) {
        if (!(per_cpu_online_mask & (1ULL << cpu)) || !policies[cpu].maximum_khz) continue;
        policy_start(&policies[cpu], driver);
        managed_count++;
    }
    if (managed_count) report_driver(driver, managed_count);
    else serial_puts("[CPUFREQ] no HWP, CPPC or _PSS: CPUs keep the firmware frequency\n");
    int throttle_supported = thermal_throttle_initialize(cpu_limit);
    if (!managed_count && !throttle_supported) return;
    for (uint32_t cpu = 0; cpu < cpu_limit; cpu++) policies[cpu].setup_pending = 1;
    sched_set_utilization_hook(governor_hook);
    for (uint32_t cpu = 0; cpu < cpu_limit; cpu++)
        if (per_cpu_online_mask & (1ULL << cpu)) sched_request_reschedule(cpu);
}

/* ── Self-test: schedutil decisions on a fake four-step driver ───────────── */

#define SELF_TEST_STEP_COUNT         4
#define SELF_TEST_STEP_KHZ           800000
#define SELF_TEST_MILLISECOND        1000000ULL
#define SELF_TEST_IDLE_MILLISECONDS  300
#define SELF_TEST_BUSY_MILLISECONDS  300

static uint32_t self_test_applied_khz;

static void self_test_apply(cpu_frequency_policy_t *policy, uint32_t frequency_khz) {
    (void)policy;
    self_test_applied_khz = frequency_khz;
}

static const cpu_frequency_driver_t self_test_driver = { "self-test", NULL, self_test_apply };

typedef struct {
    cpu_frequency_policy_t policy;
    utilization_t          utilization;
    uint64_t               now;
} self_test_t;

/* The CPU runs busy or idle for the given time with a scheduler event every millisecond; returns the applied frequency. */
static uint32_t self_test_run(self_test_t *test, uint32_t milliseconds, int busy) {
    for (uint32_t millisecond = 0; millisecond < milliseconds; millisecond++) {
        test->now += SELF_TEST_MILLISECOND;
        utilization_update(&test->utilization, test->now, busy);
        policy_event(&test->policy, test->utilization.average, test->now);
    }
    return self_test_applied_khz;
}

/* A new limit applies at the next scheduler event, inside the rate limit too. */
static uint32_t self_test_limit(self_test_t *test, uint32_t user_maximum_khz, uint32_t thermal_step) {
    test->policy.user_maximum_khz = user_maximum_khz;
    test->policy.thermal_step = thermal_step;
    test->policy.limits_changed = 1;
    return self_test_run(test, 1, 1);
}

void cpu_frequency_self_test(void) {
    static self_test_t test;
    cpu_frequency_policy_t *policy = &test.policy;
    *policy = (cpu_frequency_policy_t){ .driver = &self_test_driver, .governor = GOVERNOR_SCHEDUTIL };
    for (uint32_t index = 0; index < SELF_TEST_STEP_COUNT; index++) policy->steps[index].frequency_khz = SELF_TEST_STEP_KHZ * (index + 1);
    policy->step_count = SELF_TEST_STEP_COUNT;
    policy->minimum_khz = policy->user_minimum_khz = SELF_TEST_STEP_KHZ;
    policy->maximum_khz = policy->user_maximum_khz = policy->platform_maximum_khz = SELF_TEST_STEP_KHZ * SELF_TEST_STEP_COUNT;
    test.utilization = (utilization_t){ 0 };
    test.now = 0;
    int passed = self_test_run(&test, SELF_TEST_IDLE_MILLISECONDS, 0) == policy->minimum_khz;
    passed &= self_test_run(&test, SELF_TEST_BUSY_MILLISECONDS, 1) == policy->maximum_khz;
    passed &= self_test_limit(&test, SELF_TEST_STEP_KHZ * 3, 0) == SELF_TEST_STEP_KHZ * 3;
    passed &= self_test_limit(&test, policy->maximum_khz, 2) == SELF_TEST_STEP_KHZ * 2;
    passed &= self_test_run(&test, SELF_TEST_IDLE_MILLISECONDS, 0) == policy->minimum_khz;
    serial_puts(passed ? "[CPUFREQ] self-test: schedutil drops to 800 MHz idle, reaches 3200 MHz busy, keeps user and thermal limits\n"
                       : "[CPUFREQ] self-test FAILED: schedutil decisions on the fake driver\n");
}
