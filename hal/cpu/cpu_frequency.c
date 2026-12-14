/* hal/cpu/cpu_frequency.c — Intel HWP and AMD CPPC: the hardware picks the clock, the kernel sets limits and the energy preference (see docs/scheduler.md, "CPU frequency"). */
#include "cpu_frequency.h"
#include "cpuid.h"
#include "msr.h"
#include "per_cpu.h"
#include "platform/serial.h"
#include "sched/sched.h"
#include "sched/process.h"
#include "vfs/ramfs.h"
#include "vfs/sysfs.h"
#include <stdint.h>

#define CPUID_POWER_MANAGEMENT         0x6
#define CPUID_EAX_HWP                  (1u << 7)
#define CPUID_EAX_HWP_ENERGY_PREFERENCE (1u << 10)
#define CPUID_STRUCTURED_FEATURES      0x7
#define CPUID_EDX_HYBRID               (1u << 15)
#define CPUID_EXTENDED_BASE            0x80000000u
#define CPUID_EXTENDED_SIZES           0x80000008u
#define CPUID_EBX_AMD_CPPC             (1u << 27)
#define MSR_PLATFORM_INFO              0xCE
#define MSR_PM_ENABLE                  0x770
#define MSR_HWP_CAPABILITIES           0x771
#define MSR_HWP_REQUEST                0x774
#define MSR_AMD_CPPC_CAPABILITY        0xC00102B0u
#define MSR_AMD_CPPC_ENABLE            0xC00102B1u
#define MSR_AMD_CPPC_REQUEST           0xC00102B3u
#define PERFORMANCE_MASK               0xFFu
#define PLATFORM_INFO_EFFICIENCY_SHIFT 40      /* maximum efficiency ratio: Linux intel_pstate's minimum P-state */
#define ENERGY_PREFERENCE_SHIFT        24
#define INTEL_KILOHERTZ_PER_RATIO      100000  /* Linux intel_pstate core scaling; hybrid CPUs differ, so they show no frequency */
#define MAXIMUM_CPUS                   64

typedef enum { DRIVER_NONE, DRIVER_INTEL_HWP, DRIVER_AMD_CPPC } cpu_frequency_driver_t;
typedef enum { PREFERENCE_BALANCE_PERFORMANCE, PREFERENCE_BALANCE_POWER, PREFERENCE_COUNT } energy_preference_t;

typedef struct {
    uint8_t lowest;
    uint8_t nominal;
    uint8_t highest;
} cpu_performance_t;

static cpu_frequency_driver_t driver;
static int energy_preference_supported;
static int frequency_known;
static energy_preference_t energy_preference;
static cpu_performance_t performance[MAXIMUM_CPUS];

static const char *const preference_names[PREFERENCE_COUNT] = { "balance_performance", "balance_power" };
/* Linux HWP_EPP_* and AMD_CPPC_EPP_* values. */
static const uint8_t preference_values[2][PREFERENCE_COUNT] = { { 0x80, 0xC0 }, { 0x80, 0xBF } };

/* Intel: request min 7:0, max 15:8, desired 23:16 (0 = autonomous), preference 31:24 (SDM vol. 3 section 15.4). */
static void intel_apply(cpu_performance_t *limits) {
    msr_write(MSR_PM_ENABLE, 1);
    uint64_t capabilities = msr_read(MSR_HWP_CAPABILITIES);
    limits->highest = (uint8_t)(capabilities & PERFORMANCE_MASK);
    limits->nominal = (uint8_t)((capabilities >> 8) & PERFORMANCE_MASK);
    limits->lowest = (uint8_t)((msr_read(MSR_PLATFORM_INFO) >> PLATFORM_INFO_EFFICIENCY_SHIFT) & PERFORMANCE_MASK);
    if (!limits->lowest) limits->lowest = (uint8_t)((capabilities >> 24) & PERFORMANCE_MASK);
    uint64_t preference = energy_preference_supported ? preference_values[0][energy_preference] : 0;
    msr_write(MSR_HWP_REQUEST, limits->lowest | (uint64_t)limits->highest << 8 | preference << ENERGY_PREFERENCE_SHIFT);
}

/* AMD: request max 7:0, min 15:8, desired 23:16, preference 31:24 (Linux amd-pstate.h). */
static void amd_apply(cpu_performance_t *limits) {
    msr_write(MSR_AMD_CPPC_ENABLE, 1);
    uint64_t capabilities = msr_read(MSR_AMD_CPPC_CAPABILITY);
    limits->lowest = (uint8_t)(capabilities & PERFORMANCE_MASK);
    limits->nominal = (uint8_t)((capabilities >> 16) & PERFORMANCE_MASK);
    limits->highest = (uint8_t)((capabilities >> 24) & PERFORMANCE_MASK);
    uint64_t preference = preference_values[1][energy_preference];
    msr_write(MSR_AMD_CPPC_REQUEST, limits->highest | (uint64_t)limits->lowest << 8 | preference << ENERGY_PREFERENCE_SHIFT);
}

/* The MSRs are per CPU: the calling thread visits each CPU in turn, then gets its own affinity back. */
static void apply_on_every_cpu(void) {
    thread_t *self = sched_current();
    uint64_t original_affinity = self->affinity_mask;
    for (uint32_t cpu = 0; cpu < MAXIMUM_CPUS; cpu++) {
        if (!(per_cpu_online_mask & (1ull << cpu))) continue;
        if (sched_set_affinity(self, 1ull << cpu) == 0) sched_yield();
        if (per_cpu_current()->index != cpu) continue;
        if (driver == DRIVER_INTEL_HWP) intel_apply(&performance[cpu]);
        else amd_apply(&performance[cpu]);
    }
    if (sched_set_affinity(self, original_affinity) == 0) sched_yield();
}

void cpu_frequency_initialize(void) {
    uint32_t power_management = cpuid_maximum_leaf(0) >= CPUID_POWER_MANAGEMENT ? cpuid_query(CPUID_POWER_MANAGEMENT, 0).eax : 0;
    int amd_cppc = cpuid_maximum_leaf(CPUID_EXTENDED_BASE) >= CPUID_EXTENDED_SIZES &&
                   (cpuid_query(CPUID_EXTENDED_SIZES, 0).ebx & CPUID_EBX_AMD_CPPC);
    if (power_management & CPUID_EAX_HWP) {
        driver = DRIVER_INTEL_HWP;
        energy_preference_supported = (power_management & CPUID_EAX_HWP_ENERGY_PREFERENCE) != 0;
        frequency_known = !(cpuid_maximum_leaf(0) >= CPUID_STRUCTURED_FEATURES &&
                            (cpuid_query(CPUID_STRUCTURED_FEATURES, 0).edx & CPUID_EDX_HYBRID));
    } else if (amd_cppc) {
        driver = DRIVER_AMD_CPPC;
        energy_preference_supported = 1;
    } else {
        serial_puts("[CPUFREQ] no HWP/CPPC: the firmware keeps the clock\n");
        return;
    }
    apply_on_every_cpu();
    serial_puts(driver == DRIVER_INTEL_HWP ? "[CPUFREQ] intel_pstate: HWP on, performance " : "[CPUFREQ] amd-pstate-epp: CPPC on, performance ");
    serial_put_decimal(performance[0].lowest);
    serial_puts("..");
    serial_put_decimal(performance[0].highest);
    serial_puts("\n");
}

void cpu_frequency_power_source_changed(int on_battery) {
    energy_preference_t wanted = on_battery ? PREFERENCE_BALANCE_POWER : PREFERENCE_BALANCE_PERFORMANCE;
    if (driver == DRIVER_NONE || !energy_preference_supported || wanted == energy_preference) return;
    energy_preference = wanted;
    apply_on_every_cpu();
    serial_puts("[CPUFREQ] energy preference: ");
    serial_puts(preference_names[wanted]);
    serial_puts("\n");
}

/* ── sysfs: Linux's cpufreq policy files, one policy per CPU ─────────────── */

static int64_t preference_read(vnode_t *vnode, void *buffer, uint64_t offset, uint64_t length) {
    (void)vnode;
    char line[SYSFS_NUMBER_LINE_SIZE];
    const char *name = preference_names[__atomic_load_n(&energy_preference, __ATOMIC_RELAXED)];
    uint32_t line_length = 0;
    while (name[line_length]) { line[line_length] = name[line_length]; line_length++; }
    line[line_length++] = '\n';
    return sysfs_text_read(line, line_length, buffer, offset, length);
}

static vnode_ops_t preference_operations = { .read = preference_read };

static void text_file_add(vnode_t *directory, const char *name, const char *text) {
    uint32_t length = 0;
    while (text[length]) length++;
    ramfs_create_file(directory, name, text, length);
}

static void number_file_add(vnode_t *directory, const char *name, uint64_t value) {
    char line[SYSFS_NUMBER_LINE_SIZE];
    ramfs_create_file(directory, name, line, sysfs_decimal_line(line, (int64_t)value));
}

static void policy_add(vnode_t *cpu_root, vnode_t *policies, uint32_t cpu) {
    char name[SYSFS_NUMBER_LINE_SIZE], cpu_text[SYSFS_NUMBER_LINE_SIZE], target[SYSFS_NUMBER_LINE_SIZE];
    sysfs_numbered_name(name, "policy", cpu);
    vnode_t *policy = sysfs_directory_ensure(policies, name);
    if (!policy) return;
    text_file_add(policy, "scaling_driver", driver == DRIVER_INTEL_HWP ? "intel_pstate\n" : "amd-pstate-epp\n");
    text_file_add(policy, "scaling_governor", "powersave\n");
    text_file_add(policy, "scaling_available_governors", "performance powersave\n");
    ramfs_create_file(policy, "affected_cpus", cpu_text, sysfs_decimal_line(cpu_text, cpu));
    ramfs_create_file(policy, "related_cpus", cpu_text, sysfs_decimal_line(cpu_text, cpu));
    if (energy_preference_supported) {
        text_file_add(policy, "energy_performance_available_preferences", "default performance balance_performance balance_power power\n");
        ramfs_create_node(policy, "energy_performance_preference", VFS_TYPE_REG, &preference_operations, NULL);
    }
    if (frequency_known) {
        const cpu_performance_t *limits = &performance[cpu];
        number_file_add(policy, "cpuinfo_min_freq", (uint64_t)limits->lowest * INTEL_KILOHERTZ_PER_RATIO);
        number_file_add(policy, "cpuinfo_max_freq", (uint64_t)limits->highest * INTEL_KILOHERTZ_PER_RATIO);
        number_file_add(policy, "scaling_min_freq", (uint64_t)limits->lowest * INTEL_KILOHERTZ_PER_RATIO);
        number_file_add(policy, "scaling_max_freq", (uint64_t)limits->highest * INTEL_KILOHERTZ_PER_RATIO);
        number_file_add(policy, "base_frequency", (uint64_t)limits->nominal * INTEL_KILOHERTZ_PER_RATIO);
    }
    sysfs_numbered_name(target, "../cpufreq/policy", cpu);
    sysfs_numbered_name(name, "cpu", cpu);
    vnode_t *cpu_directory = sysfs_directory_ensure(cpu_root, name);
    if (cpu_directory) ramfs_create_symlink(cpu_directory, "cpufreq", target);
}

void cpu_frequency_sysfs_initialize(void) {
    if (driver == DRIVER_NONE) return;
    vnode_t *cpu_root = sysfs_system_cpu_directory();
    vnode_t *policies = sysfs_directory_ensure(cpu_root, "cpufreq");
    for (uint32_t cpu = 0; policies && cpu < MAXIMUM_CPUS; cpu++)
        if (per_cpu_online_mask & (1ull << cpu)) policy_add(cpu_root, policies, cpu);
}
