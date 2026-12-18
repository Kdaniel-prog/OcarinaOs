/* kernel/hal/cpu/power/thermal_throttle.c — PROCHOT throttle events like Linux therm_throt.c: high/low threshold interrupts on the LVT thermal entry. */
#include "thermal_throttle.h"
#include "hal/cpu/interrupts/idt.h"
#include "hal/cpu/interrupts/local_apic.h"
#include "hal/cpu/msr.h"
#include "hal/cpu/smp/per_cpu.h"
#include "hal/platform/serial.h"
#include "vfs/pseudo_filesystems/sysfs/sysfs.h"

#define CPUID_FEATURES                1
#define CPUID_EDX_LOCAL_APIC          (1U << 9)
#define CPUID_EDX_THERMAL_MONITOR     (1U << 22)   /* ACPI: thermal monitor and clock control MSRs */
#define CPUID_EDX_AUTOMATIC_CLOCK     (1U << 29)   /* TM1 */
#define MSR_IA32_THERM_INTERRUPT      0x19B
#define MSR_IA32_THERM_STATUS         0x19C
#define MSR_IA32_MISC_ENABLE          0x1A0
#define MISC_ENABLE_TM1               (1ULL << 3)
#define THERM_INTERRUPT_HIGH_ENABLE   (1ULL << 0)
#define THERM_INTERRUPT_LOW_ENABLE    (1ULL << 1)
#define THERM_STATUS_PROCHOT          (1ULL << 0)
#define THERM_STATUS_PROCHOT_LOG      (1ULL << 1)
#define THERM_STATUS_LOG_BITS         0xAAAAULL    /* bits 1, 3, ... 15 are sticky logs, cleared by writing 0 (R/WC0) */
#define LVT_MASKED                    0x10000U
#define LVT_DELIVERY_MODE_MASK        0x700U
#define LVT_DELIVERY_SMI              0x200U
#define CPU_DIRECTORY                 "devices/system/cpu/cpu"

static int supported;
static uint8_t vector;
static uint64_t throttle_counts[SMP_MAXIMUM_CPUS];
static uint8_t throttled[SMP_MAXIMUM_CPUS];

static void report_change(uint32_t cpu, int now_throttled) {
    serial_puts("[THERMAL] CPU");
    serial_put_decimal(cpu);
    serial_puts(now_throttled ? ": core temperature above threshold, cpu clock throttled (total events = "
                              : ": core temperature/speed normal (total events = ");
    serial_put_decimal(throttle_counts[cpu]);
    serial_puts(")\n");
}

/* Interrupt context: the high threshold fires on entering PROCHOT, the low one on leaving it. */
static void thermal_interrupt(void *context) {
    (void)context;
    uint32_t cpu = per_cpu_current()->index;
    uint64_t status = msr_read(MSR_IA32_THERM_STATUS);
    int now_throttled = (status & THERM_STATUS_PROCHOT) != 0;
    msr_write(MSR_IA32_THERM_STATUS, status & THERM_STATUS_LOG_BITS & ~THERM_STATUS_PROCHOT_LOG);
    if (now_throttled == throttled[cpu]) return;
    throttled[cpu] = (uint8_t)now_throttled;
    if (now_throttled) throttle_counts[cpu]++;
    report_change(cpu, now_throttled);
}

static int show_count(void *object, text_t *text) { return text_append_decimal_line(text, *(const uint64_t *)object); }

static const sysfs_attribute_t count_attribute = { "core_throttle_count", SYSFS_READ_ONLY, show_count, NULL };
static sysfs_binding_t *count_bindings;

static void sysfs_add(uint32_t cpu) {
    char path[SYSFS_PATH_MAX];
    text_t text = TEXT_INITIALIZER(path);
    text_append(&text, CPU_DIRECTORY);
    text_append_decimal(&text, cpu);
    text_append(&text, "/thermal_throttle");
    sysfs_attribute_add(sysfs_directory(path), &count_attribute, &throttle_counts[cpu], &count_bindings);
}

int thermal_throttle_initialize(uint32_t cpu_limit) {
    uint32_t eax, ebx, ecx, edx;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(CPUID_FEATURES), "c"(0));
    uint32_t required = CPUID_EDX_LOCAL_APIC | CPUID_EDX_THERMAL_MONITOR | CPUID_EDX_AUTOMATIC_CLOCK;
    if ((edx & required) != required) return 0;
    int allocated = idt_allocate_vector(thermal_interrupt, NULL);
    if (allocated < 0) return 0;
    vector = (uint8_t)allocated;
    for (uint32_t cpu = 0; cpu < cpu_limit; cpu++)
        if (per_cpu_online_mask & (1ULL << cpu)) sysfs_add(cpu);
    supported = 1;
    serial_puts("[THERMAL] thermal monitor interrupt on every CPU (PROCHOT throttle events)\n");
    return 1;
}

void thermal_throttle_initialize_current_cpu(void) {
    if (!supported) return;
    uint64_t misc_enable = msr_read(MSR_IA32_MISC_ENABLE);
    uint32_t firmware_entry = local_apic_thermal_entry();
    if ((misc_enable & MISC_ENABLE_TM1) && (firmware_entry & LVT_DELIVERY_MODE_MASK) == LVT_DELIVERY_SMI) return;
    local_apic_set_thermal_entry(vector | LVT_MASKED);
    msr_write(MSR_IA32_THERM_INTERRUPT, msr_read(MSR_IA32_THERM_INTERRUPT) | THERM_INTERRUPT_HIGH_ENABLE | THERM_INTERRUPT_LOW_ENABLE);
    msr_write(MSR_IA32_MISC_ENABLE, misc_enable | MISC_ENABLE_TM1);
    local_apic_set_thermal_entry(vector);
}
