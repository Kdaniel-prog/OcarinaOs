/* hal/cpu/local_apic.c — Local APIC in xAPIC (MMIO) mode; see docs/drivers/platform.md. */
#include "local_apic.h"
#include "msr.h"
#include "idt.h"
#include "spinlock.h"
#include "platform/serial.h"
#include "../../kernel/mm/vmm.h"

#define LOCAL_APIC_REGISTER_WINDOW     0x1000
#define LOCAL_APIC_REGISTER_ID         0x020
#define LOCAL_APIC_REGISTER_TASK_PRIORITY 0x080
#define LOCAL_APIC_REGISTER_EOI        0x0B0
#define LOCAL_APIC_REGISTER_SPURIOUS   0x0F0
#define LOCAL_APIC_REGISTER_ERROR_STATUS 0x280
#define LOCAL_APIC_REGISTER_LVT_TIMER  0x320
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
#define LOCAL_APIC_TIMER_PERIODIC      0x20000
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
    local_apic_enable_current();
    bootstrap_apic_id = local_apic_id();
    serial_puts("[APIC] bootstrap LAPIC enabled, id ");
    serial_put_decimal(bootstrap_apic_id);
    serial_puts("\n");
}

void local_apic_initialize_application_processor(void) {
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

/* Sleeps in hlt between reference ticks, so the reference interrupt must already be routed. */
uint32_t local_apic_timer_calibrate(volatile uint64_t *reference_counter, uint32_t reference_ticks) {
    uint64_t flags = interrupts_save_and_disable();
    local_apic_write(LOCAL_APIC_REGISTER_TIMER_DIVIDE, LOCAL_APIC_TIMER_DIVIDE_BY_16);
    uint64_t start_tick = *reference_counter;
    while (*reference_counter == start_tick) __asm__ volatile("sti; hlt; cli");
    local_apic_write(LOCAL_APIC_REGISTER_TIMER_INITIAL, LOCAL_APIC_TIMER_MAXIMUM_COUNT);
    start_tick = *reference_counter;
    while (*reference_counter - start_tick < reference_ticks) __asm__ volatile("sti; hlt; cli");
    uint32_t elapsed = LOCAL_APIC_TIMER_MAXIMUM_COUNT - local_apic_read(LOCAL_APIC_REGISTER_TIMER_CURRENT);
    local_apic_write(LOCAL_APIC_REGISTER_TIMER_INITIAL, 0);
    interrupts_restore(flags);
    return elapsed / reference_ticks;
}

void local_apic_timer_start_periodic(uint8_t vector, uint32_t initial_count) {
    local_apic_write(LOCAL_APIC_REGISTER_TIMER_DIVIDE, LOCAL_APIC_TIMER_DIVIDE_BY_16);
    local_apic_write(LOCAL_APIC_REGISTER_LVT_TIMER, LOCAL_APIC_TIMER_PERIODIC | vector);
    local_apic_write(LOCAL_APIC_REGISTER_TIMER_INITIAL, initial_count);
}
