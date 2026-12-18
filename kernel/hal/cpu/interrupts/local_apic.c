/* kernel/hal/cpu/interrupts/local_apic.c — Local APIC in xAPIC (MMIO) mode; see docs/drivers/platform.md. */
#include "local_apic.h"
#include "hal/cpu/msr.h"
#include "idt.h"
#include "hal/cpu/smp/per_cpu.h"
#include "hal/cpu/spinlock.h"
#include "hal/platform/serial.h"
#include "mm/virtual/vmm.h"

#define LOCAL_APIC_REGISTER_WINDOW     0x1000
#define LOCAL_APIC_REGISTER_ID         0x020
#define LOCAL_APIC_REGISTER_TASK_PRIORITY 0x080
#define LOCAL_APIC_REGISTER_EOI        0x0B0
#define LOCAL_APIC_REGISTER_SPURIOUS   0x0F0
#define LOCAL_APIC_REGISTER_ERROR_STATUS 0x280
#define LOCAL_APIC_REGISTER_INTERRUPT_COMMAND_LOW  0x300
#define LOCAL_APIC_REGISTER_INTERRUPT_COMMAND_HIGH 0x310
#define LOCAL_APIC_REGISTER_LVT_TIMER  0x320
#define LOCAL_APIC_REGISTER_LVT_THERMAL 0x330
#define LOCAL_APIC_REGISTER_LVT_LINT0  0x350
#define LOCAL_APIC_REGISTER_LVT_LINT1  0x360
#define LOCAL_APIC_REGISTER_LVT_ERROR  0x370
#define LOCAL_APIC_REGISTER_TIMER_INITIAL 0x380
#define LOCAL_APIC_REGISTER_TIMER_CURRENT 0x390
#define LOCAL_APIC_REGISTER_TIMER_DIVIDE  0x3E0

#define LOCAL_APIC_ID_SHIFT            24
#define LOCAL_APIC_SOFTWARE_ENABLE     0x100
#define LOCAL_APIC_LVT_MASKED          0x10000
#define LOCAL_APIC_LVT_DELIVERY_NMI    0x400
#define LOCAL_APIC_COMMAND_DELIVERY_NMI 0x400   /* ICR delivery mode 100b; the vector field is ignored */
#define LOCAL_APIC_COMMAND_DELIVERY_INIT 0x500
#define LOCAL_APIC_COMMAND_DELIVERY_STARTUP 0x600   /* the vector field is the start page number */
#define LOCAL_APIC_STARTUP_PAGE_SHIFT  12
#define LOCAL_APIC_TIMER_TSC_DEADLINE  0x40000
#define LOCAL_APIC_DELIVERY_PENDING    0x1000
#define LOCAL_APIC_ICR_LEVEL_ASSERT    0x4000
#define LOCAL_APIC_ICR_ALL_EXCLUDING_SELF 0xC0000
#define LOCAL_APIC_DESTINATION_SHIFT   24
#define MSR_TSC_DEADLINE               0x6E0
#define LOCAL_APIC_TIMER_DIVIDE_BY_16  0x3
#define LOCAL_APIC_TIMER_MAXIMUM_COUNT 0xFFFFFFFFu
#define MSR_APIC_BASE_ENABLE           (1ULL << 11)

static volatile uint32_t *local_apic_registers;
static uint32_t bootstrap_apic_id;

static uint32_t local_apic_read(uint32_t register_offset) {
    return local_apic_registers[register_offset / sizeof(uint32_t)];
}

static void local_apic_write(uint32_t register_offset, uint32_t value) {
    local_apic_registers[register_offset / sizeof(uint32_t)] = value;
}

/* LINT0 carries the 8259 PIC (ExtINT), which stays masked; LINT1 is wired to NMI on PC platforms. */
static void local_apic_enable_current(void) {
    msr_write(MSR_APIC_BASE, msr_read(MSR_APIC_BASE) | MSR_APIC_BASE_ENABLE);
    local_apic_write(LOCAL_APIC_REGISTER_TASK_PRIORITY, 0);
    local_apic_write(LOCAL_APIC_REGISTER_LVT_TIMER, LOCAL_APIC_LVT_MASKED);
    local_apic_write(LOCAL_APIC_REGISTER_LVT_LINT0, LOCAL_APIC_LVT_MASKED);
    local_apic_write(LOCAL_APIC_REGISTER_LVT_LINT1, LOCAL_APIC_LVT_DELIVERY_NMI);
    local_apic_write(LOCAL_APIC_REGISTER_LVT_ERROR, LOCAL_APIC_LVT_MASKED);
    local_apic_write(LOCAL_APIC_REGISTER_ERROR_STATUS, 0);
    local_apic_write(LOCAL_APIC_REGISTER_SPURIOUS, LOCAL_APIC_SOFTWARE_ENABLE | IDT_VECTOR_SPURIOUS);
    local_apic_write(LOCAL_APIC_REGISTER_EOI, 0);
}

void local_apic_initialize_bootstrap(uint64_t physical_address) {
    local_apic_registers = (volatile uint32_t *)vmm_map_mmio(physical_address, LOCAL_APIC_REGISTER_WINDOW);
    if (!local_apic_registers) { serial_puts("[APIC] FATAL: cannot map the local APIC\n"); for (;;) __asm__ volatile("hlt"); }
    local_apic_enable_current();
    bootstrap_apic_id = local_apic_id();
    per_cpu_current()->local_apic_id = bootstrap_apic_id;
    serial_puts("[APIC] bootstrap LAPIC enabled, id ");
    serial_put_decimal(bootstrap_apic_id);
    serial_puts("\n");
}

void local_apic_initialize_application_processor(void) {
    local_apic_enable_current();
    per_cpu_current()->local_apic_id = local_apic_id();
}

void local_apic_resume(void) {
    local_apic_enable_current();
}

uint32_t local_apic_id(void) {
    return local_apic_read(LOCAL_APIC_REGISTER_ID) >> LOCAL_APIC_ID_SHIFT;
}

uint32_t local_apic_bootstrap_id(void) {
    return bootstrap_apic_id;
}

void local_apic_end_of_interrupt(void) {
    local_apic_write(LOCAL_APIC_REGISTER_EOI, 0);
}

/* Interrupts stay off across the two ICR writes: a handler that sends an IPI in between would redirect this one. */
static void send_interrupt_command(uint32_t destination_apic_id, uint32_t command) {
    uint64_t flags = interrupts_save_and_disable();
    while (local_apic_read(LOCAL_APIC_REGISTER_INTERRUPT_COMMAND_LOW) & LOCAL_APIC_DELIVERY_PENDING) __asm__ volatile("pause");
    local_apic_write(LOCAL_APIC_REGISTER_INTERRUPT_COMMAND_HIGH, destination_apic_id << LOCAL_APIC_DESTINATION_SHIFT);
    local_apic_write(LOCAL_APIC_REGISTER_INTERRUPT_COMMAND_LOW, command);
    interrupts_restore(flags);
}

void local_apic_send_ipi(uint32_t destination_apic_id, uint8_t vector) {
    send_interrupt_command(destination_apic_id, vector);
}

void local_apic_send_nmi(uint32_t destination_apic_id) {
    send_interrupt_command(destination_apic_id, LOCAL_APIC_COMMAND_DELIVERY_NMI);
}

void local_apic_send_init(uint32_t destination_apic_id) {
    send_interrupt_command(destination_apic_id, LOCAL_APIC_COMMAND_DELIVERY_INIT | LOCAL_APIC_ICR_LEVEL_ASSERT);
}

void local_apic_send_startup(uint32_t destination_apic_id, uint64_t start_page) {
    send_interrupt_command(destination_apic_id, LOCAL_APIC_COMMAND_DELIVERY_STARTUP | (uint32_t)(start_page >> LOCAL_APIC_STARTUP_PAGE_SHIFT));
}

void local_apic_timer_start_counting(void) {
    local_apic_write(LOCAL_APIC_REGISTER_TIMER_DIVIDE, LOCAL_APIC_TIMER_DIVIDE_BY_16);
    local_apic_write(LOCAL_APIC_REGISTER_LVT_TIMER, LOCAL_APIC_LVT_MASKED);
    local_apic_write(LOCAL_APIC_REGISTER_TIMER_INITIAL, LOCAL_APIC_TIMER_MAXIMUM_COUNT);
}

uint32_t local_apic_timer_elapsed_counts(void) {
    return LOCAL_APIC_TIMER_MAXIMUM_COUNT - local_apic_read(LOCAL_APIC_REGISTER_TIMER_CURRENT);
}

void local_apic_timer_set_one_shot(uint8_t vector, int tsc_deadline_mode) {
    local_apic_write(LOCAL_APIC_REGISTER_TIMER_INITIAL, 0);
    local_apic_write(LOCAL_APIC_REGISTER_TIMER_DIVIDE, LOCAL_APIC_TIMER_DIVIDE_BY_16);
    local_apic_write(LOCAL_APIC_REGISTER_LVT_TIMER, vector | (tsc_deadline_mode ? LOCAL_APIC_TIMER_TSC_DEADLINE : 0));
}

void local_apic_timer_arm_counts(uint32_t counts) {
    local_apic_write(LOCAL_APIC_REGISTER_TIMER_INITIAL, counts);
}

/* In TSC-deadline mode, 0 disarms the timer and a deadline in the past fires at once. */
void local_apic_timer_arm_tsc_deadline(uint64_t tsc_value) {
    msr_write(MSR_TSC_DEADLINE, tsc_value);
}

uint32_t local_apic_thermal_entry(void) { return local_apic_read(LOCAL_APIC_REGISTER_LVT_THERMAL); }

void local_apic_set_thermal_entry(uint32_t entry) { local_apic_write(LOCAL_APIC_REGISTER_LVT_THERMAL, entry); }
