/* kernel/device/cpu.c — /sys/devices/system/cpu: online/possible/present and per-CPU topology from the APIC IDs (drivers/base/topology.c names). */
#include "device.h"
#include "hal/cpu/smp/per_cpu.h"
#include "mm/heap/heap.h"
#include "lib/memory.h"
#include <stddef.h>

#define CPUID_TOPOLOGY_LEAF       0x0B
#define CPUID_LEVEL_TYPE_SMT      1
#define CPUID_LEVEL_TYPE_CORE     2
#define CPUID_SHIFT_MASK          0x1F
#define CPUID_LEVEL_TYPE_SHIFT    8
#define CPUID_LEVEL_TYPE_MASK     0xFF

typedef struct {
    device_t device;
    uint32_t index;
} cpu_device_t;

typedef enum { CPU_SET_THREAD_SIBLINGS, CPU_SET_PACKAGE } cpu_set_t;

static device_t system_device, cpu_root;
static bus_type_t cpu_bus_type = { .name = "cpu" };
static uint32_t smt_shift, package_shift;   /* APIC ID bits below the core and the package fields */

static void cpuid(uint32_t leaf, uint32_t subleaf, uint32_t registers[4]) {
    __asm__ volatile("cpuid" : "=a"(registers[0]), "=b"(registers[1]), "=c"(registers[2]), "=d"(registers[3]) : "a"(leaf), "c"(subleaf));
}

/* CPUID leaf 0x0B levels give the field widths; without it every CPU is its own package with one thread. */
static void topology_shifts_read(void) {
    uint32_t registers[4];
    cpuid(0, 0, registers);
    if (registers[0] < CPUID_TOPOLOGY_LEAF) return;
    for (uint32_t level = 0; level < 2; level++) {
        cpuid(CPUID_TOPOLOGY_LEAF, level, registers);
        uint32_t type = (registers[2] >> CPUID_LEVEL_TYPE_SHIFT) & CPUID_LEVEL_TYPE_MASK;
        if (type == CPUID_LEVEL_TYPE_SMT) smt_shift = registers[0] & CPUID_SHIFT_MASK;
        if (type == CPUID_LEVEL_TYPE_CORE) package_shift = registers[0] & CPUID_SHIFT_MASK;
    }
}

static uint32_t package_of(uint32_t cpu) { return per_cpu_blocks[cpu].local_apic_id >> package_shift; }
static uint32_t core_of(uint32_t cpu) {
    uint32_t core_bits = package_shift > smt_shift ? package_shift - smt_shift : 0;
    return (per_cpu_blocks[cpu].local_apic_id >> smt_shift) & ((1u << core_bits) - 1);
}

static int cpu_in_set(uint32_t cpu, uint32_t member, cpu_set_t set) {
    if (!(per_cpu_online_mask & (1ull << member)) || package_of(member) != package_of(cpu)) return 0;
    return set == CPU_SET_PACKAGE || core_of(member) == core_of(cpu);
}

/* Linux cpulist format: "0-3,6". */
static void cpu_list_append(text_t *text, uint64_t mask) {
    int first = 1;
    for (uint32_t cpu = 0; cpu < SMP_MAXIMUM_CPUS; cpu++) {
        if (!(mask & (1ull << cpu))) continue;
        uint32_t last = cpu;
        while (last + 1 < SMP_MAXIMUM_CPUS && (mask & (1ull << (last + 1)))) last++;
        if (!first) text_append(text, ",");
        text_append_decimal(text, cpu);
        if (last > cpu) { text_append(text, "-"); text_append_decimal(text, last); }
        first = 0;
        cpu = last;
    }
    text_append(text, "\n");
}

static int online_show(void *object, text_t *text) { (void)object; cpu_list_append(text, per_cpu_online_mask); return 0; }

static uint32_t index_of(void *object) { return ((cpu_device_t *)object)->index; }

static int set_show(void *object, text_t *text, cpu_set_t set) {
    uint64_t mask = 0;
    for (uint32_t member = 0; member < SMP_MAXIMUM_CPUS; member++)
        if (cpu_in_set(index_of(object), member, set)) mask |= 1ull << member;
    cpu_list_append(text, mask);
    return 0;
}

static int decimal_line(text_t *text, uint32_t value) {
    text_append_decimal(text, value);
    text_append(text, "\n");
    return 0;
}

static int package_show(void *object, text_t *text) { return decimal_line(text, package_of(index_of(object))); }
static int core_show(void *object, text_t *text) { return decimal_line(text, core_of(index_of(object))); }
static int die_show(void *object, text_t *text) { (void)object; return decimal_line(text, 0); }
static int thread_siblings_show(void *object, text_t *text) { return set_show(object, text, CPU_SET_THREAD_SIBLINGS); }
static int package_cpus_show(void *object, text_t *text) { return set_show(object, text, CPU_SET_PACKAGE); }

static const sysfs_attribute_t online_attribute = { "online", SYSFS_READ_ONLY, online_show, NULL };
static const sysfs_attribute_t possible_attribute = { "possible", SYSFS_READ_ONLY, online_show, NULL };
static const sysfs_attribute_t present_attribute = { "present", SYSFS_READ_ONLY, online_show, NULL };
static const device_attribute_t *const root_attributes[] = { &online_attribute, &possible_attribute, &present_attribute, NULL };

static const sysfs_attribute_t topology_attributes[] = {
    { "physical_package_id", SYSFS_READ_ONLY, package_show, NULL },
    { "core_id", SYSFS_READ_ONLY, core_show, NULL },
    { "die_id", SYSFS_READ_ONLY, die_show, NULL },
    { "thread_siblings_list", SYSFS_READ_ONLY, thread_siblings_show, NULL },
    { "core_cpus_list", SYSFS_READ_ONLY, thread_siblings_show, NULL },
    { "core_siblings_list", SYSFS_READ_ONLY, package_cpus_show, NULL },
    { "package_cpus_list", SYSFS_READ_ONLY, package_cpus_show, NULL },
};

static void cpu_device_add(uint32_t index) {
    cpu_device_t *cpu = kmalloc(sizeof(cpu_device_t));
    if (!cpu) return;
    memset(cpu, 0, sizeof(cpu_device_t));
    cpu->index = index;
    text_t name = TEXT_INITIALIZER(cpu->device.name);
    text_append(&name, "cpu");
    text_append_decimal(&name, index);
    cpu->device.parent = &cpu_root;
    cpu->device.bus = &cpu_bus_type;
    device_add(&cpu->device);
    vnode_t *topology = sysfs_directory_child(cpu->device.sysfs_directory, "topology");
    for (unsigned attribute = 0; attribute < sizeof(topology_attributes) / sizeof(topology_attributes[0]); attribute++)
        sysfs_attribute_add(topology, &topology_attributes[attribute], &cpu->device, &cpu->device.bindings);
}

void cpu_devices_initialize(void) {
    topology_shifts_read();
    bus_register(&cpu_bus_type);
    text_t system_name = TEXT_INITIALIZER(system_device.name), root_name = TEXT_INITIALIZER(cpu_root.name);
    text_append(&system_name, "system");
    text_append(&root_name, "cpu");
    device_add(&system_device);
    cpu_root.parent = &system_device;
    cpu_root.attributes = root_attributes;
    device_add(&cpu_root);
    for (uint32_t index = 0; index < SMP_MAXIMUM_CPUS; index++)
        if (per_cpu_online_mask & (1ull << index)) cpu_device_add(index);
}
