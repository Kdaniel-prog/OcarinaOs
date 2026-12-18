/* kernel/hal/platform/io_apic.c — IOAPIC driver and 8259 PIC shutdown; see docs/drivers/platform.md. */
#include "io_apic.h"
#include "hal/platform/acpi/acpi.h"
#include "serial.h"
#include "hal/cpu/port_io.h"
#include "hal/cpu/interrupts/local_apic.h"
#include "hal/cpu/spinlock.h"
#include "mm/virtual/vmm.h"
#include "mm/heap/heap.h"

#define IO_APIC_REGISTER_SELECT     0x00
#define IO_APIC_REGISTER_WINDOW     0x10
#define IO_APIC_MAPPING_SIZE        0x20
#define IO_APIC_VERSION             0x01
#define IO_APIC_REDIRECTION_TABLE   0x10
#define IO_APIC_MAXIMUM_ENTRY_SHIFT 16
#define IO_APIC_REDIRECTION_MASKED      (1u << 16)
#define IO_APIC_REDIRECTION_LEVEL       (1u << 15)
#define IO_APIC_REDIRECTION_ACTIVE_LOW  (1u << 13)
#define IO_APIC_DESTINATION_SHIFT   24

#define PIC_MASTER_COMMAND  0x20
#define PIC_MASTER_DATA     0x21
#define PIC_SLAVE_COMMAND   0xA0
#define PIC_SLAVE_DATA      0xA1
#define PIC_INITIALIZE      0x11
#define PIC_MASTER_VECTOR   0x20
#define PIC_SLAVE_VECTOR    0x28
#define PIC_MASTER_CASCADE  0x04
#define PIC_SLAVE_CASCADE   0x02
#define PIC_MODE_8086       0x01
#define PIC_MASK_ALL        0xFF

typedef struct {
    volatile uint32_t *registers;
    uint32_t global_interrupt_base;
    uint32_t input_count;
} io_apic_t;

static io_apic_t io_apics[ACPI_MAXIMUM_IO_APICS];
static int io_apic_count;
static spinlock_t io_apic_lock = SPINLOCK_INITIALIZER;
static uint64_t *saved_entries;   /* every redirection entry, high word first, allocated only over a sleep */

static uint32_t io_apic_read(const io_apic_t *io_apic, uint32_t register_index) {
    io_apic->registers[IO_APIC_REGISTER_SELECT / sizeof(uint32_t)] = register_index;
    return io_apic->registers[IO_APIC_REGISTER_WINDOW / sizeof(uint32_t)];
}

static void io_apic_write(const io_apic_t *io_apic, uint32_t register_index, uint32_t value) {
    io_apic->registers[IO_APIC_REGISTER_SELECT / sizeof(uint32_t)] = register_index;
    io_apic->registers[IO_APIC_REGISTER_WINDOW / sizeof(uint32_t)] = value;
}

/* Remap the PIC away from the exception vectors first, so a stray PIC interrupt cannot look like a CPU fault. */
static void legacy_pic_disable(void) {
    port_write8(PIC_MASTER_COMMAND, PIC_INITIALIZE);
    port_write8(PIC_SLAVE_COMMAND, PIC_INITIALIZE);
    port_write8(PIC_MASTER_DATA, PIC_MASTER_VECTOR);
    port_write8(PIC_SLAVE_DATA, PIC_SLAVE_VECTOR);
    port_write8(PIC_MASTER_DATA, PIC_MASTER_CASCADE);
    port_write8(PIC_SLAVE_DATA, PIC_SLAVE_CASCADE);
    port_write8(PIC_MASTER_DATA, PIC_MODE_8086);
    port_write8(PIC_SLAVE_DATA, PIC_MODE_8086);
    port_write8(PIC_MASTER_DATA, PIC_MASK_ALL);
    port_write8(PIC_SLAVE_DATA, PIC_MASK_ALL);
}

static void io_apic_set_entry(const io_apic_t *io_apic, uint32_t input, uint32_t low, uint32_t high) {
    uint32_t register_index = IO_APIC_REDIRECTION_TABLE + input * 2;
    io_apic_write(io_apic, register_index, IO_APIC_REDIRECTION_MASKED);
    io_apic_write(io_apic, register_index + 1, high);
    io_apic_write(io_apic, register_index, low);
}

void io_apic_initialize(void) {
    legacy_pic_disable();
    const acpi_platform_t *platform = acpi_platform();
    for (int index = 0; index < platform->io_apic_count; index++) {
        volatile uint32_t *registers = vmm_map_mmio(platform->io_apics[index].physical_address, IO_APIC_MAPPING_SIZE);
        if (!registers) continue;
        io_apic_t *io_apic = &io_apics[io_apic_count++];
        io_apic->registers = registers;
        io_apic->global_interrupt_base = platform->io_apics[index].global_interrupt_base;
        io_apic->input_count = ((io_apic_read(io_apic, IO_APIC_VERSION) >> IO_APIC_MAXIMUM_ENTRY_SHIFT) & 0xFF) + 1;
        for (uint32_t input = 0; input < io_apic->input_count; input++)
            io_apic_set_entry(io_apic, input, IO_APIC_REDIRECTION_MASKED, 0);
        serial_puts("[APIC] IOAPIC ");
        serial_put_decimal(platform->io_apics[index].id);
        serial_puts(": ");
        serial_put_decimal(io_apic->input_count);
        serial_puts(" inputs from GSI ");
        serial_put_decimal(io_apic->global_interrupt_base);
        serial_puts("\n");
    }
    serial_puts("[APIC] IOAPIC routing active, 8259 PIC masked\n");
}

/* Linux ioapic_suspend: the entries survive S3 in RAM only. */
int io_apic_suspend(void) {
    uint32_t total = 0;
    for (int index = 0; index < io_apic_count; index++) total += io_apics[index].input_count;
    saved_entries = kmalloc(total * sizeof(uint64_t));
    if (!saved_entries) return 0;
    uint64_t *entry = saved_entries;
    for (int index = 0; index < io_apic_count; index++)
        for (uint32_t input = 0; input < io_apics[index].input_count; input++) {
            uint32_t register_index = IO_APIC_REDIRECTION_TABLE + input * 2;
            *entry++ = (uint64_t)io_apic_read(&io_apics[index], register_index + 1) << 32 | io_apic_read(&io_apics[index], register_index);
        }
    return 1;
}

void io_apic_resume(void) {
    legacy_pic_disable();
    const uint64_t *entry = saved_entries;
    for (int index = 0; entry && index < io_apic_count; index++)
        for (uint32_t input = 0; input < io_apics[index].input_count; input++, entry++)
            io_apic_set_entry(&io_apics[index], input, (uint32_t)*entry, (uint32_t)(*entry >> 32));
    kfree(saved_entries);
    saved_entries = NULL;
}

int io_apic_override_line(uint8_t irq, io_apic_line_t *line) {
    const acpi_platform_t *platform = acpi_platform();
    for (int index = 0; index < platform->override_count; index++) {
        const acpi_interrupt_override_t *override = &platform->overrides[index];
        if (override->source_irq != irq) continue;
        line->active_low = (override->flags & ACPI_POLARITY_MASK) == ACPI_POLARITY_ACTIVE_LOW;
        line->level_triggered = (override->flags & ACPI_TRIGGER_MASK) == ACPI_TRIGGER_LEVEL;
        line->global_interrupt = override->global_interrupt;
        return 1;
    }
    return 0;
}

/* ISA IRQs are edge-triggered and active-high unless the MADT overrides them. */
io_apic_line_t io_apic_legacy_line(uint8_t irq) {
    io_apic_line_t line = { .global_interrupt = irq };
    io_apic_override_line(irq, &line);
    return line;
}

static const io_apic_t *io_apic_for_global_interrupt(uint32_t global_interrupt) {
    for (int index = 0; index < io_apic_count; index++) {
        const io_apic_t *io_apic = &io_apics[index];
        if (global_interrupt >= io_apic->global_interrupt_base &&
            global_interrupt < io_apic->global_interrupt_base + io_apic->input_count) return io_apic;
    }
    return 0;
}

static void io_apic_program_line(const io_apic_line_t *line, uint32_t low_bits) {
    const io_apic_t *io_apic = io_apic_for_global_interrupt(line->global_interrupt);
    if (!io_apic) {
        serial_puts("[APIC] no IOAPIC input for GSI ");
        serial_put_decimal(line->global_interrupt);
        serial_puts("\n");
        return;
    }
    if (line->active_low) low_bits |= IO_APIC_REDIRECTION_ACTIVE_LOW;
    if (line->level_triggered) low_bits |= IO_APIC_REDIRECTION_LEVEL;
    uint64_t flags = spinlock_acquire_save(&io_apic_lock);
    io_apic_set_entry(io_apic, line->global_interrupt - io_apic->global_interrupt_base, low_bits,
                      local_apic_bootstrap_id() << IO_APIC_DESTINATION_SHIFT);
    spinlock_release_restore(&io_apic_lock, flags);
}

void io_apic_route_line(const io_apic_line_t *line, uint8_t vector) {
    io_apic_program_line(line, vector);
}

void io_apic_mask_line(const io_apic_line_t *line) {
    io_apic_program_line(line, IO_APIC_REDIRECTION_MASKED);
}

void io_apic_route_legacy_irq(uint8_t irq, uint8_t vector) {
    io_apic_line_t line = io_apic_legacy_line(irq);
    io_apic_route_line(&line, vector);
}

void io_apic_mask_legacy_irq(uint8_t irq) {
    io_apic_line_t line = io_apic_legacy_line(irq);
    io_apic_mask_line(&line);
}
