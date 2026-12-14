/* hal/cpu/cpu_idle.c — CPU idle states and the governor that picks one from the next timer event (see docs/scheduler.md, "Idle states"). */
#include "cpu_idle.h"
#include "cpuid.h"
#include "per_cpu.h"
#include "port_io.h"
#include "platform/acpi_interpreter.h"
#include "platform/serial.h"
#include "platform/system_timer.h"
#include "vfs/ramfs.h"
#include "mm/heap.h"
#include <uacpi/acpi.h>
#include <uacpi/tables.h>
#include <stddef.h>

#define CPUID_FEATURES                 0x1
#define CPUID_ECX_MONITOR              (1u << 3)
#define CPUID_MONITOR                  0x5
#define CPUID_MONITOR_ECX_EXTENSIONS   (1u << 0)
#define CPUID_MONITOR_ECX_INTERRUPT_BREAK (1u << 1)
#define CPUID_POWER_MANAGEMENT         0x6
#define CPUID_EAX_ALWAYS_RUNNING_APIC_TIMER (1u << 2)
#define MWAIT_ECX_INTERRUPT_BREAK      1u
#define MWAIT_SUBSTATE_BITS            4
#define MWAIT_SUBSTATE_MASK            0xFu
#define MWAIT_CSTATE_SHIFT             4
#define TARGET_RESIDENCY_FACTOR        2      /* Linux acpi_idle: target residency = 2 x exit latency */
#define AVERAGE_WEIGHT_SHIFT           3      /* 1/8 weight for the newest idle period */
#define PREDICTION_MARGIN              2      /* an idle period may run twice the recent average before the timer wins */
#define NANOSECONDS_PER_MICROSECOND    1000ull
#define SYSFS_DIRECTORY_PERMISSIONS    0755
#define ATTRIBUTE_TEXT_LENGTH          24
#define ACPI_STATE_C1                  1
#define ACPI_STATE_C2                  2
#define COUNTER_KEY_CPU_SHIFT          16
#define COUNTER_KEY_STATE_SHIFT        8
#define COUNTER_KEY_FIELD_MASK         0xFFu

typedef struct {
    uint64_t usage;
    uint64_t time_nanoseconds;
} cpu_idle_counters_t;

typedef struct {
    uint64_t            average_idle_nanoseconds;   // menu-style correction: woken early by device interrupts
    cpu_idle_counters_t counters[CPU_IDLE_STATE_MAXIMUM];
} cpu_idle_cpu_t;

typedef enum { ATTRIBUTE_USAGE, ATTRIBUTE_TIME } counter_attribute_t;

static cpu_idle_state_t states[CPU_IDLE_STATE_MAXIMUM];
static int state_count;
static cpu_idle_cpu_t *cpus;            // one per online CPU, allocated once the states are known
static uint32_t cpu_count;
static int ready;
static int interrupt_break;             // MWAIT may wait with interrupts off and still wake on one
static uint16_t power_management_timer_port;

int cpu_idle_mwait_supported(void) {
    if (!(cpuid_query(CPUID_FEATURES, 0).ecx & CPUID_ECX_MONITOR) || cpuid_maximum_leaf(0) < CPUID_MONITOR) return 0;
    return (cpuid_query(CPUID_MONITOR, 0).ecx & CPUID_MONITOR_ECX_EXTENSIONS) != 0;
}

/* CPUID leaf 5 EDX lists the sub-states each MWAIT C-state has; a hint for one with none would not idle (Linux acpi_processor_ffh_cstate_probe). */
static int mwait_hint_supported(uint32_t hint) {
    uint32_t substates = cpuid_query(CPUID_MONITOR, 0).edx;
    uint32_t cstate = ((hint >> MWAIT_CSTATE_SHIFT) + 1) & MWAIT_SUBSTATE_MASK;
    return ((substates >> (cstate * MWAIT_SUBSTATE_BITS)) & MWAIT_SUBSTATE_MASK) > (hint & MWAIT_SUBSTATE_MASK);
}

static uint64_t target_residency_nanoseconds(const cpu_idle_state_t *state) {
    return (uint64_t)state->exit_latency_microseconds * TARGET_RESIDENCY_FACTOR * NANOSECONDS_PER_MICROSECOND;
}

/* Without ARAT the LAPIC timer stops from C2 on (Linux lapic_timer_check_state); no HPET broadcast yet, so those states go. */
static int state_usable(const cpu_idle_state_t *state, int always_running_timer) {
    if (state->acpi_type >= ACPI_STATE_C2 && !always_running_timer) return 0;
    return state->entry != CPU_IDLE_ENTRY_MWAIT || mwait_hint_supported(state->address);
}

static void states_filter(int found) {
    int always_running_timer = cpuid_maximum_leaf(0) >= CPUID_POWER_MANAGEMENT &&
                               (cpuid_query(CPUID_POWER_MANAGEMENT, 0).eax & CPUID_EAX_ALWAYS_RUNNING_APIC_TIMER);
    state_count = 1;   // states[0] is C1
    for (int index = 1; index < found; index++)
        if (state_usable(&states[index], always_running_timer)) states[state_count++] = states[index];
}

static void report_states(void) {
    serial_puts("[IDLE] states:");
    for (int index = 0; index < state_count; index++) {
        serial_puts(index ? ", " : " ");
        serial_puts(states[index].name);
        serial_puts(" (");
        serial_puts(states[index].description);
        serial_puts(")");
    }
    serial_puts(", governor: next timer event\n");
}

static void power_management_timer_find(void) {
    struct acpi_fadt *fadt;
    if (uacpi_table_fadt(&fadt) == UACPI_STATUS_OK && fadt->x_pm_tmr_blk.address_space_id == UACPI_ADDRESS_SPACE_SYSTEM_IO)
        power_management_timer_port = (uint16_t)fadt->x_pm_tmr_blk.address;
}

void cpu_idle_initialize(void) {
    int found = acpi_processor_idle_states(states, CPU_IDLE_STATE_MAXIMUM);
    if (found == 0 || states[0].acpi_type != ACPI_STATE_C1) {
        if (found == CPU_IDLE_STATE_MAXIMUM) found--;
        for (int index = found; index > 0; index--) states[index] = states[index - 1];
        states[0] = (cpu_idle_state_t){ "C1", "ACPI HLT", CPU_IDLE_ENTRY_HALT, ACPI_STATE_C1, 0, 1 };   // Linux's default C1
        found++;
    }
    states_filter(found);
    interrupt_break = cpu_idle_mwait_supported() && (cpuid_query(CPUID_MONITOR, 0).ecx & CPUID_MONITOR_ECX_INTERRUPT_BREAK);
    power_management_timer_find();
    cpu_count = (uint32_t)(64 - __builtin_clzll(per_cpu_online_mask));
    cpus = kmalloc(sizeof(cpu_idle_cpu_t) * cpu_count);
    if (cpus) {
        for (uint32_t cpu = 0; cpu < cpu_count; cpu++) cpus[cpu] = (cpu_idle_cpu_t){ 0 };
        __atomic_store_n(&ready, 1, __ATOMIC_RELEASE);
    }
    report_states();
}

/* Deepest state whose target residency fits the predicted idle time; the scan is bounded by CPU_IDLE_STATE_MAXIMUM. */
static int state_choose(const cpu_idle_cpu_t *cpu, uint64_t now, uint64_t next_event) {
    uint64_t predicted = next_event ? (next_event > now ? next_event - now : 0) : UINT64_MAX;
    uint64_t typical = cpu->average_idle_nanoseconds * PREDICTION_MARGIN;
    if (typical && typical < predicted) predicted = typical;
    int chosen = 0;
    for (int index = 1; index < state_count; index++)
        if (target_residency_nanoseconds(&states[index]) <= predicted) chosen = index;
    return chosen;
}

/* A store to reschedule_requested ends the wait as an interrupt does (Linux mwait_idle_with_hints). */
static void enter_mwait(uint32_t hint) {
    per_cpu_t *cpu = per_cpu_current();
    __asm__ volatile("monitor" :: "a"(&cpu->reschedule_requested), "c"(0), "d"(0));
    if (cpu->reschedule_requested) return;
    if (interrupt_break) __asm__ volatile("mwait; sti; nop; cli" :: "a"(hint), "c"(MWAIT_ECX_INTERRUPT_BREAK));
    else __asm__ volatile("sti; mwait; cli" :: "a"(hint), "c"(0));
}

/* Reading the level register enters C2; the PM timer read stalls until the chipset stops the clock (Linux acpi_idle_do_entry). */
static void enter_io_port(uint16_t port) {
    port_read8(port);
    if (power_management_timer_port) port_read32(power_management_timer_port);
    __asm__ volatile("sti; nop; cli");
}

static void state_enter(const cpu_idle_state_t *state) {
    if (state->entry == CPU_IDLE_ENTRY_MWAIT) enter_mwait(state->address);
    else if (state->entry == CPU_IDLE_ENTRY_IO_PORT) enter_io_port((uint16_t)state->address);
    else __asm__ volatile("sti; hlt; cli");
}

void cpu_idle_enter(uint64_t next_event) {
    uint32_t index = per_cpu_current()->index;
    if (!__atomic_load_n(&ready, __ATOMIC_ACQUIRE) || index >= cpu_count) {
        __asm__ volatile("sti; hlt; cli");
        return;
    }
    cpu_idle_cpu_t *cpu = &cpus[index];
    uint64_t start = system_timer_nanoseconds();
    int chosen = state_choose(cpu, start, next_event);
    state_enter(&states[chosen]);
    uint64_t idle = system_timer_nanoseconds() - start;
    cpu->counters[chosen].usage++;
    cpu->counters[chosen].time_nanoseconds += idle;
    cpu->average_idle_nanoseconds += ((int64_t)idle - (int64_t)cpu->average_idle_nanoseconds) >> AVERAGE_WEIGHT_SHIFT;
}

/* ── sysfs: Linux's cpuidle layout ───────────────────────────────────────── */

static uint64_t decimal_text(char *text, uint64_t value) {
    char digits[ATTRIBUTE_TEXT_LENGTH];
    uint64_t count = 0, length = 0;
    do { digits[count++] = (char)('0' + value % 10); value /= 10; } while (value);
    while (count) text[length++] = digits[--count];
    text[length++] = '\n';
    return length;
}

static int64_t text_read(const char *text, uint64_t text_length, void *buffer, uint64_t offset, uint64_t length) {
    if (offset >= text_length) return 0;
    if (length > text_length - offset) length = text_length - offset;
    for (uint64_t index = 0; index < length; index++) ((char *)buffer)[index] = text[offset + index];
    return (int64_t)length;
}

/* private packs CPU, state and attribute into one key. */
static int64_t counter_read(vnode_t *vnode, void *buffer, uint64_t offset, uint64_t length) {
    uintptr_t key = (uintptr_t)vnode->private;
    const cpu_idle_counters_t *counters = &cpus[key >> COUNTER_KEY_CPU_SHIFT].counters[(key >> COUNTER_KEY_STATE_SHIFT) & COUNTER_KEY_FIELD_MASK];
    uint64_t value = (key & COUNTER_KEY_FIELD_MASK) == ATTRIBUTE_USAGE ? counters->usage : counters->time_nanoseconds / NANOSECONDS_PER_MICROSECOND;
    char text[ATTRIBUTE_TEXT_LENGTH];
    return text_read(text, decimal_text(text, value), buffer, offset, length);
}

static vnode_ops_t counter_operations = { .read = counter_read };

static vnode_t *directory_ensure(vnode_t *parent, const char *name) {
    if (!parent) return NULL;
    vnode_t *existing = ramfs_child(parent, name);
    return existing ? existing : ramfs_mkdir(parent, name);
}

static void text_attribute_add(vnode_t *directory, const char *name, const char *text) {
    uint32_t length = 0;
    char line[CPU_IDLE_DESCRIPTION_LENGTH + 1];
    while (text[length] && length < CPU_IDLE_DESCRIPTION_LENGTH) { line[length] = text[length]; length++; }
    line[length++] = '\n';
    ramfs_create_file(directory, name, line, length);
}

static void number_attribute_add(vnode_t *directory, const char *name, uint64_t value) {
    char text[ATTRIBUTE_TEXT_LENGTH];
    ramfs_create_file(directory, name, text, (uint32_t)decimal_text(text, value));
}

static void state_directory_add(vnode_t *cpuidle, uint32_t cpu, int index) {
    char name[] = "state0";
    name[sizeof(name) - 2] = (char)('0' + index);
    vnode_t *directory = directory_ensure(cpuidle, name);
    if (!directory) return;
    const cpu_idle_state_t *state = &states[index];
    text_attribute_add(directory, "name", state->name);
    text_attribute_add(directory, "desc", state->description);
    number_attribute_add(directory, "latency", state->exit_latency_microseconds);
    number_attribute_add(directory, "residency", target_residency_nanoseconds(state) / NANOSECONDS_PER_MICROSECOND);
    uintptr_t key = ((uintptr_t)cpu << COUNTER_KEY_CPU_SHIFT) | ((uintptr_t)index << COUNTER_KEY_STATE_SHIFT);
    ramfs_create_node(directory, "usage", VFS_TYPE_REG, &counter_operations, (void *)(key | ATTRIBUTE_USAGE));
    ramfs_create_node(directory, "time", VFS_TYPE_REG, &counter_operations, (void *)(key | ATTRIBUTE_TIME));
}

static void cpu_name(char *name, uint32_t cpu) {
    const char prefix[] = "cpu";
    uint32_t length = 0;
    while (prefix[length]) { name[length] = prefix[length]; length++; }
    char text[ATTRIBUTE_TEXT_LENGTH];
    uint64_t digits = decimal_text(text, cpu) - 1;
    for (uint64_t index = 0; index < digits; index++) name[length++] = text[index];
    name[length] = '\0';
}

void cpu_idle_sysfs_initialize(void) {
    vnode_t *devices;
    if (!ready || vfs_lookup("/sys/devices", &devices) != 0) return;
    vnode_t *cpu_root = directory_ensure(directory_ensure(devices, "system"), "cpu");
    vnode_release(devices);
    vnode_t *driver = directory_ensure(cpu_root, "cpuidle");
    if (driver) {
        text_attribute_add(driver, "current_driver", "acpi_idle");
        text_attribute_add(driver, "current_governor_ro", "menu");
    }
    for (uint32_t cpu = 0; cpu < cpu_count; cpu++) {
        if (!(per_cpu_online_mask & (1ull << cpu))) continue;
        char name[ATTRIBUTE_TEXT_LENGTH];
        cpu_name(name, cpu);
        vnode_t *cpuidle = directory_ensure(directory_ensure(cpu_root, name), "cpuidle");
        for (int index = 0; cpuidle && index < state_count; index++) state_directory_add(cpuidle, cpu, index);
    }
}
