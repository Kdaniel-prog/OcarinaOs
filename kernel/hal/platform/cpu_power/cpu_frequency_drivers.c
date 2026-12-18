/* kernel/hal/platform/cpu_power/cpu_frequency_drivers.c — Intel HWP, AMD CPPC MSRs, ACPI _CPC and _PSS backends (Intel SDM vol. 3 section 15.4, ACPI 6.5 section 8.4.6-8.4.7). */
#include "cpu_frequency.h"
#include "hal/platform/acpi/interpreter/acpi_interpreter.h"
#include "hal/platform/acpi/devices/acpi_processor.h"
#include "hal/cpu/msr.h"
#include "hal/cpu/smp/per_cpu.h"
#include "hal/cpu/port_io.h"
#include "mm/virtual/vmm.h"
#include <uacpi/acpi.h>
#include <uacpi/notify.h>
#include <uacpi/uacpi.h>

#define CPUID_VENDOR                  0
#define CPUID_POWER_MANAGEMENT        6
#define CPUID_EXTENDED_BASE           0x80000000U
#define CPUID_EXTENDED_ADDRESS_SIZES  0x80000008U
#define CPUID_EAX_HWP                 (1U << 7)
#define CPUID_EBX_CPPC                (1U << 27)
#define VENDOR_INTEL_EBX              0x756E6547U   /* "Genu" */
#define VENDOR_AMD_EBX                0x68747541U   /* "Auth" */
#define MSR_IA32_PERF_CTL             0x199
#define MSR_AMD_PERF_CTL              0xC0010062U
#define MSR_PM_ENABLE                 0x770
#define MSR_HWP_CAPABILITIES          0x771
#define MSR_HWP_REQUEST               0x774
#define MSR_AMD_CPPC_CAP1             0xC00102B0U
#define MSR_AMD_CPPC_ENABLE           0xC00102B1U
#define MSR_AMD_CPPC_REQ              0xC00102B3U
#define PERFORMANCE_FIELD_MASK        0xFFU
#define REQUEST_PERFORMANCE_FIELDS    0xFFFFFFULL   /* HWP min/max/desired, AMD max/min/desired: bytes 0-2 */
#define REQUEST_PREFERENCE_SHIFT      24            /* energy performance preference, bits 31:24 */
#define CPUID_EAX_HWP_PREFERENCE      (1U << 10)
#define HWP_PREFERENCE_BALANCE_PERFORMANCE 0x80   /* Linux HWP_EPP_BALANCE_PERFORMANCE, also amd-pstate's */
#define HWP_PREFERENCE_BALANCE_POWER  0xC0   /* HWP_EPP_BALANCE_POWER */
#define AMD_PREFERENCE_BALANCE_POWER  0xBF   /* AMD_CPPC_EPP_BALANCE_POWERSAVE */
#define HWP_LOWEST_SHIFT              24
#define HWP_KHZ_PER_PERFORMANCE       100000        /* intel_pstate: one HWP level is 100 MHz on non-hybrid cores */
#define AMD_NOMINAL_SHIFT             16
#define AMD_HIGHEST_SHIFT             24
#define PERF_CTL_CONTROL_MASK         0xFFFFULL
#define GENERIC_REGISTER_DESCRIPTOR   0x82
#define GENERIC_REGISTER_LENGTH       15
#define CPC_HEADER_ENTRIES            2
#define CPC_HIGHEST_PERFORMANCE       0
#define CPC_NOMINAL_PERFORMANCE       1
#define CPC_LOWEST_PERFORMANCE        3
#define CPC_DESIRED_PERFORMANCE       5
#define CPC_ENABLE                    14
#define CPC_NOMINAL_FREQUENCY         20
#define PSS_ENTRY_FIELDS              6
#define PSS_FREQUENCY                 0
#define PSS_LATENCY                   2
#define PSS_CONTROL                   4
#define NOTIFY_PERFORMANCE_CHANGED    0x80
#define KILOHERTZ_PER_MEGAHERTZ       1000
#define NANOSECONDS_PER_MICROSECOND   1000

/* A Generic Register from _PCT or _CPC (ACPI 6.5 section 6.4.3.7); functional fixed hardware means an MSR on x86. */
typedef struct {
    uint8_t  address_space;
    uint8_t  bit_width;
    uint8_t  bit_offset;
    uint64_t address;
    volatile void *memory;
} acpi_register_t;

static acpi_register_t control_registers[SMP_MAXIMUM_CPUS];   // _PCT control or _CPC DesiredPerformance, per CPU
static uint32_t vendor;

static void cpuid(uint32_t leaf, uint32_t registers[4]) {
    __asm__ volatile("cpuid" : "=a"(registers[0]), "=b"(registers[1]), "=c"(registers[2]), "=d"(registers[3]) : "a"(leaf), "c"(0));
}

static uint32_t cpuid_register(uint32_t leaf, int index) {
    uint32_t registers[4];
    cpuid(leaf & CPUID_EXTENDED_BASE, registers);
    if (registers[0] < leaf) return 0;
    cpuid(leaf, registers);
    return registers[index];
}

static int online(uint32_t cpu) { return (per_cpu_online_mask & (1ULL << cpu)) != 0; }

/* ── Generic registers ────────────────────────────────────────────────── */

static uint64_t width_mask(uint8_t bit_width) { return bit_width >= 64 ? ~0ULL : (1ULL << bit_width) - 1; }

static int register_parse(uacpi_object *object, acpi_register_t *parsed) {
    uacpi_data_view view;
    if (uacpi_object_get_buffer(object, &view) != UACPI_STATUS_OK || view.length < GENERIC_REGISTER_LENGTH) return 0;
    const uint8_t *bytes = view.const_bytes;
    if (bytes[0] != GENERIC_REGISTER_DESCRIPTOR) return 0;
    *parsed = (acpi_register_t){ bytes[3], bytes[4], bytes[5], 0, NULL };
    for (int index = 7; index >= 0; index--) parsed->address = parsed->address << 8 | bytes[7 + index];
    if (!parsed->address) return 0;
    if (parsed->address_space == ACPI_AS_ID_SYS_MEM) parsed->memory = vmm_map_firmware_region(parsed->address, sizeof(uint64_t));
    return parsed->address_space == ACPI_AS_ID_FFH || parsed->address_space == ACPI_AS_ID_SYS_IO || parsed->memory;
}

static uint64_t register_read(const acpi_register_t *source) {
    uint64_t value = 0;
    if (source->address_space == ACPI_AS_ID_FFH) value = msr_read((uint32_t)source->address);
    else if (source->address_space == ACPI_AS_ID_SYS_IO && source->bit_width + source->bit_offset <= 8) value = port_read8((uint16_t)source->address);
    else if (source->address_space == ACPI_AS_ID_SYS_IO && source->bit_width + source->bit_offset <= 16) value = port_read16((uint16_t)source->address);
    else if (source->address_space == ACPI_AS_ID_SYS_IO) value = port_read32((uint16_t)source->address);
    else if (!source->memory) value = 0;
    else if (source->bit_width + source->bit_offset <= 32) value = *(volatile uint32_t *)source->memory;
    else value = *(volatile uint64_t *)source->memory;
    return value >> source->bit_offset & width_mask(source->bit_width);
}

/* Read-modify-write of the register's bit field; port and memory registers are written whole. */
static void register_write(const acpi_register_t *target, uint64_t value) {
    uint64_t mask = width_mask(target->bit_width) << target->bit_offset;
    uint64_t field = (value << target->bit_offset) & mask;
    if (target->address_space == ACPI_AS_ID_FFH) {
        msr_write((uint32_t)target->address, (msr_read((uint32_t)target->address) & ~mask) | field);
    } else if (target->address_space == ACPI_AS_ID_SYS_IO) {
        if (target->bit_width + target->bit_offset <= 8) port_write8((uint16_t)target->address, (uint8_t)field);
        else if (target->bit_width + target->bit_offset <= 16) port_write16((uint16_t)target->address, (uint16_t)field);
        else port_write32((uint16_t)target->address, (uint32_t)field);
    } else if (target->memory && target->bit_width + target->bit_offset <= 32) {
        *(volatile uint32_t *)target->memory = (uint32_t)field;
    } else if (target->memory) {
        *(volatile uint64_t *)target->memory = field;
    }
}

/* ── Intel HWP (intel_cpufreq: HWP driven by schedutil) ────────────────── */

static void hwp_setup(cpu_frequency_policy_t *policy) {
    (void)policy;
    msr_write(MSR_PM_ENABLE, 1);
}

/* Desired performance is the governor's choice, the floor is the lowest level and the ceiling the policy maximum; the preference follows the power source. */
static void continuous_request(uint32_t request_msr, const cpu_frequency_policy_t *policy, uint32_t frequency_khz, int amd_layout) {
    uint64_t desired = cpu_frequency_performance(policy, frequency_khz) & PERFORMANCE_FIELD_MASK;
    uint64_t maximum = (uint64_t)cpu_frequency_effective_maximum(policy) * policy->nominal_performance / policy->nominal_khz;
    if (maximum < desired) maximum = desired;
    uint64_t minimum = policy->lowest_performance & PERFORMANCE_FIELD_MASK;
    uint64_t fields = amd_layout ? (maximum | minimum << 8) : (minimum | maximum << 8);
    uint64_t kept_mask = ~REQUEST_PERFORMANCE_FIELDS;
    if (policy->energy_preference_supported) {
        kept_mask &= ~(PERFORMANCE_FIELD_MASK << REQUEST_PREFERENCE_SHIFT);
        fields |= (uint64_t)policy->energy_preferences[policy->on_battery] << REQUEST_PREFERENCE_SHIFT;
    }
    msr_write(request_msr, (msr_read(request_msr) & kept_mask) | fields | desired << 16);
}

static void hwp_apply(cpu_frequency_policy_t *policy, uint32_t frequency_khz) {
    continuous_request(MSR_HWP_REQUEST, policy, frequency_khz, 0);
}

static const cpu_frequency_driver_t hwp_driver = { "intel_cpufreq", hwp_setup, hwp_apply };

static void continuous_policy(cpu_frequency_policy_t *policy, uint32_t lowest, uint32_t highest) {
    policy->lowest_performance = lowest;
    policy->highest_performance = highest;
    policy->minimum_khz = (uint32_t)((uint64_t)lowest * policy->nominal_khz / policy->nominal_performance);
    policy->maximum_khz = (uint32_t)((uint64_t)highest * policy->nominal_khz / policy->nominal_performance);
}

/* Capabilities come from the bootstrap CPU: symmetric cores assumed (hybrid CPUs are GAP-5). */
static int hwp_probe(cpu_frequency_policy_t *policies, uint32_t cpu_count) {
    if (vendor != VENDOR_INTEL_EBX || !(cpuid_register(CPUID_POWER_MANAGEMENT, 0) & CPUID_EAX_HWP)) return 0;
    uint64_t capabilities = msr_read(MSR_HWP_CAPABILITIES);
    for (uint32_t cpu = 0; cpu < cpu_count; cpu++) {
        if (!online(cpu)) continue;
        policies[cpu].nominal_performance = 1;
        policies[cpu].nominal_khz = HWP_KHZ_PER_PERFORMANCE;
        policies[cpu].energy_preference_supported = (cpuid_register(CPUID_POWER_MANAGEMENT, 0) & CPUID_EAX_HWP_PREFERENCE) != 0;
        policies[cpu].energy_preferences[0] = HWP_PREFERENCE_BALANCE_PERFORMANCE;
        policies[cpu].energy_preferences[1] = HWP_PREFERENCE_BALANCE_POWER;
        continuous_policy(&policies[cpu], (uint32_t)(capabilities >> HWP_LOWEST_SHIFT) & PERFORMANCE_FIELD_MASK,
                          (uint32_t)capabilities & PERFORMANCE_FIELD_MASK);
    }
    return 1;
}

/* ── ACPI _CPC ────────────────────────────────────────────────────────── */

typedef struct {
    uacpi_object      *package;
    uacpi_object_array entries;   // NumEntries, Revision, then the registers
} cpc_t;

static int cpc_load(uacpi_namespace_node *processor, cpc_t *cpc) {
    cpc->package = NULL;
    uint64_t entry_count;
    if (uacpi_eval_simple_package(processor, "_CPC", &cpc->package) != UACPI_STATUS_OK) return 0;
    if (uacpi_object_get_package(cpc->package, &cpc->entries) == UACPI_STATUS_OK && cpc->entries.count > CPC_HEADER_ENTRIES &&
        uacpi_object_get_integer(cpc->entries.objects[0], &entry_count) == UACPI_STATUS_OK && entry_count == cpc->entries.count)
        return 1;
    uacpi_object_unref(cpc->package);
    return 0;
}

/* An entry as an integer or a register; returns 0 when absent or unsupported (PCC registers need the PCC mailbox). */
static int cpc_register(const cpc_t *cpc, uint32_t index, acpi_register_t *parsed) {
    return index + CPC_HEADER_ENTRIES < cpc->entries.count && register_parse(cpc->entries.objects[index + CPC_HEADER_ENTRIES], parsed);
}

static int cpc_value(const cpc_t *cpc, uint32_t index, uint64_t *value) {
    if (index + CPC_HEADER_ENTRIES >= cpc->entries.count) return 0;
    uacpi_object *entry = cpc->entries.objects[index + CPC_HEADER_ENTRIES];
    if (uacpi_object_get_integer(entry, value) == UACPI_STATUS_OK) return 1;
    acpi_register_t source;
    if (!register_parse(entry, &source)) return 0;
    *value = register_read(&source);
    return 1;
}

/* Fills the performance range and the nominal frequency of a continuous policy from _CPC; desired gets the DesiredPerformance register. */
static int cpc_policy(uacpi_namespace_node *processor, cpu_frequency_policy_t *policy, acpi_register_t *desired) {
    cpc_t cpc;
    if (!processor || !cpc_load(processor, &cpc)) return 0;
    uint64_t highest, nominal, lowest, nominal_megahertz;
    int valid = cpc_value(&cpc, CPC_HIGHEST_PERFORMANCE, &highest) && cpc_value(&cpc, CPC_NOMINAL_PERFORMANCE, &nominal) &&
                cpc_value(&cpc, CPC_LOWEST_PERFORMANCE, &lowest) && cpc_value(&cpc, CPC_NOMINAL_FREQUENCY, &nominal_megahertz) &&
                nominal && nominal_megahertz && lowest <= nominal && nominal <= highest &&
                (!desired || cpc_register(&cpc, CPC_DESIRED_PERFORMANCE, desired));
    acpi_register_t enable;
    if (valid && desired && cpc_register(&cpc, CPC_ENABLE, &enable)) register_write(&enable, 1);
    uacpi_object_unref(cpc.package);
    if (!valid) return 0;
    policy->nominal_performance = (uint32_t)nominal;
    policy->nominal_khz = (uint32_t)(nominal_megahertz * KILOHERTZ_PER_MEGAHERTZ);
    continuous_policy(policy, (uint32_t)lowest, (uint32_t)highest);
    return 1;
}

static void cpc_apply(cpu_frequency_policy_t *policy, uint32_t frequency_khz) {
    register_write(&control_registers[policy->cpu], cpu_frequency_performance(policy, frequency_khz));
}

static const cpu_frequency_driver_t cpc_driver = { "cppc_cpufreq", NULL, cpc_apply };

/* ── AMD CPPC MSRs (amd-pstate passive: _CPC gives the nominal frequency) ── */

static void amd_setup(cpu_frequency_policy_t *policy) {
    (void)policy;
    msr_write(MSR_AMD_CPPC_ENABLE, 1);
}

static void amd_apply(cpu_frequency_policy_t *policy, uint32_t frequency_khz) {
    continuous_request(MSR_AMD_CPPC_REQ, policy, frequency_khz, 1);
}

static const cpu_frequency_driver_t amd_driver = { "amd-pstate", amd_setup, amd_apply };

/* Linux enables CPPC before reading CAP1; _CPC of the bootstrap CPU gives the nominal frequency, cores assumed symmetric. */
static int amd_probe(cpu_frequency_policy_t *policies, uint32_t cpu_count) {
    if (vendor != VENDOR_AMD_EBX || !(cpuid_register(CPUID_EXTENDED_ADDRESS_SIZES, 1) & CPUID_EBX_CPPC)) return 0;
    cpu_frequency_policy_t bootstrap = policies[0];
    if (!cpc_policy(acpi_processor_node(0), &bootstrap, NULL)) return 0;
    msr_write(MSR_AMD_CPPC_ENABLE, 1);
    uint64_t capabilities = msr_read(MSR_AMD_CPPC_CAP1);
    uint32_t nominal = (uint32_t)(capabilities >> AMD_NOMINAL_SHIFT) & PERFORMANCE_FIELD_MASK;
    if (!nominal) return 0;
    for (uint32_t cpu = 0; cpu < cpu_count; cpu++) {
        if (!online(cpu)) continue;
        policies[cpu].nominal_performance = nominal;
        policies[cpu].nominal_khz = bootstrap.nominal_khz;
        policies[cpu].energy_preference_supported = 1;
        policies[cpu].energy_preferences[0] = HWP_PREFERENCE_BALANCE_PERFORMANCE;
        policies[cpu].energy_preferences[1] = AMD_PREFERENCE_BALANCE_POWER;
        continuous_policy(&policies[cpu], (uint32_t)capabilities & PERFORMANCE_FIELD_MASK,
                          (uint32_t)(capabilities >> AMD_HIGHEST_SHIFT) & PERFORMANCE_FIELD_MASK);
    }
    return 1;
}

static int cpc_probe(cpu_frequency_policy_t *policies, uint32_t cpu_count) {
    int managed = 0;
    for (uint32_t cpu = 0; cpu < cpu_count; cpu++) {
        cpu_frequency_policy_t probed = policies[cpu];
        if (!online(cpu) || !cpc_policy(acpi_processor_node(cpu), &probed, &control_registers[cpu])) continue;
        policies[cpu] = probed;
        managed++;
    }
    return managed;
}

/* ── ACPI _PSS / _PCT / _PPC (acpi-cpufreq) ────────────────────────────── */

static void pss_apply(cpu_frequency_policy_t *policy, uint32_t frequency_khz) {
    uint64_t control = policy->steps[0].control;
    for (uint32_t index = 0; index < policy->step_count; index++)
        if (policy->steps[index].frequency_khz == frequency_khz) control = policy->steps[index].control;
    const acpi_register_t *target = &control_registers[policy->cpu];
    if (target->address_space != ACPI_AS_ID_FFH) register_write(target, control);
    else if (vendor == VENDOR_AMD_EBX) msr_write(MSR_AMD_PERF_CTL, control);
    else msr_write(MSR_IA32_PERF_CTL, (msr_read(MSR_IA32_PERF_CTL) & ~PERF_CTL_CONTROL_MASK) | (control & PERF_CTL_CONTROL_MASK));
}

static const cpu_frequency_driver_t pss_driver = { "acpi-cpufreq", NULL, pss_apply };

/* One _PSS package: {CoreFrequency, Power, Latency, BusMasterLatency, Control, Status}, inserted in ascending order. */
static int pss_step_add(cpu_frequency_policy_t *policy, uacpi_object *state) {
    uacpi_object_array fields;
    uint64_t megahertz, latency, control;
    if (uacpi_object_get_package(state, &fields) != UACPI_STATUS_OK || fields.count < PSS_ENTRY_FIELDS ||
        uacpi_object_get_integer(fields.objects[PSS_FREQUENCY], &megahertz) != UACPI_STATUS_OK || !megahertz ||
        uacpi_object_get_integer(fields.objects[PSS_LATENCY], &latency) != UACPI_STATUS_OK ||
        uacpi_object_get_integer(fields.objects[PSS_CONTROL], &control) != UACPI_STATUS_OK) return 0;
    uint32_t frequency_khz = (uint32_t)(megahertz * KILOHERTZ_PER_MEGAHERTZ), index = policy->step_count++;
    for (; index && policy->steps[index - 1].frequency_khz > frequency_khz; index--) policy->steps[index] = policy->steps[index - 1];
    policy->steps[index] = (cpu_frequency_step_t){ frequency_khz, control };
    if (latency * NANOSECONDS_PER_MICROSECOND > policy->transition_latency_nanoseconds)
        policy->transition_latency_nanoseconds = (uint32_t)(latency * NANOSECONDS_PER_MICROSECOND);
    return 1;
}

static int pss_steps(uacpi_namespace_node *processor, cpu_frequency_policy_t *policy) {
    uacpi_object *package = NULL;
    uacpi_object_array states;
    policy->step_count = 0;
    if (uacpi_eval_simple_package(processor, "_PSS", &package) != UACPI_STATUS_OK) return 0;
    int valid = uacpi_object_get_package(package, &states) == UACPI_STATUS_OK && states.count &&
                states.count <= CPU_FREQUENCY_MAXIMUM_STEPS;
    for (uacpi_size index = 0; valid && index < states.count; index++) valid = pss_step_add(policy, states.objects[index]);
    uacpi_object_unref(package);
    if (!valid) return 0;
    policy->minimum_khz = policy->steps[0].frequency_khz;
    policy->maximum_khz = policy->steps[policy->step_count - 1].frequency_khz;
    return 1;
}

static int pct_control(uacpi_namespace_node *processor, acpi_register_t *control) {
    uacpi_object *package = NULL;
    uacpi_object_array registers;
    if (uacpi_eval_simple_package(processor, "_PCT", &package) != UACPI_STATUS_OK) return 0;
    int valid = uacpi_object_get_package(package, &registers) == UACPI_STATUS_OK && registers.count >= 2 &&
                register_parse(registers.objects[0], control);
    uacpi_object_unref(package);
    return valid;
}

/* _PPC: index of the fastest P-state the platform allows now (0 = all of them). */
static void ppc_apply(uacpi_namespace_node *processor, cpu_frequency_policy_t *policy) {
    uint64_t limit_index = 0;
    if (uacpi_eval_simple_integer(processor, "_PPC", &limit_index) != UACPI_STATUS_OK || limit_index >= policy->step_count) limit_index = 0;
    __atomic_store_n(&policy->platform_maximum_khz, policy->steps[policy->step_count - 1 - limit_index].frequency_khz, __ATOMIC_RELEASE);
}

/* Notify(processor, 0x80): _PPC changed (ACPI 6.5 section 8.4.7.3); runs in the ACPI work context. */
static uacpi_status processor_notify(uacpi_handle context, uacpi_namespace_node *node, uacpi_u64 value) {
    cpu_frequency_policy_t *policy = context;
    if (value != NOTIFY_PERFORMANCE_CHANGED) return UACPI_STATUS_OK;
    ppc_apply(node, policy);
    cpu_frequency_limits_changed(policy->cpu);
    return UACPI_STATUS_OK;
}

static int pss_probe(cpu_frequency_policy_t *policies, uint32_t cpu_count) {
    int managed = 0;
    for (uint32_t cpu = 0; cpu < cpu_count; cpu++) {
        uacpi_namespace_node *processor = online(cpu) ? acpi_processor_node(cpu) : NULL;
        cpu_frequency_policy_t probed = policies[cpu];
        if (!processor || !pss_steps(processor, &probed) || !pct_control(processor, &control_registers[cpu])) continue;
        ppc_apply(processor, &probed);
        policies[cpu] = probed;
        uacpi_install_notify_handler(processor, processor_notify, &policies[cpu]);
        managed++;
    }
    return managed;
}

const cpu_frequency_driver_t *cpu_frequency_driver_probe(cpu_frequency_policy_t *policies, uint32_t cpu_count) {
    vendor = cpuid_register(CPUID_VENDOR, 1);
    if (hwp_probe(policies, cpu_count)) return &hwp_driver;
    if (!acpi_interpreter_ready()) return NULL;
    if (amd_probe(policies, cpu_count)) return &amd_driver;
    if (cpc_probe(policies, cpu_count)) return &cpc_driver;
    if (pss_probe(policies, cpu_count)) return &pss_driver;
    return NULL;
}
