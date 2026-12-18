/* kernel/hal/platform/io_apic.h — IOAPIC routing of ISA IRQs and PCI interrupt lines, replaces the 8259 PIC (see docs/drivers/platform.md). */
#pragma once
#include <stdint.h>

/* A global system interrupt (GSI) with its trigger mode and polarity, from the MADT or an ACPI resource. */
typedef struct {
    uint32_t global_interrupt;
    uint8_t  level_triggered;
    uint8_t  active_low;
} io_apic_line_t;

/* Mask the 8259 PIC and every IOAPIC input; needs acpi_initialize() and the bootstrap LAPIC. */
void io_apic_initialize(void);
/* System sleep: keeps every redirection entry (0 when out of memory); resume masks the 8259 again and writes them back. */
int  io_apic_suspend(void);
void io_apic_resume(void);
/* Fills line from the MADT interrupt source override of ISA IRQ irq; returns 0 (line untouched) without one. */
int io_apic_override_line(uint8_t irq, io_apic_line_t *line);
/* ISA IRQ irq after the MADT interrupt source overrides. */
io_apic_line_t io_apic_legacy_line(uint8_t irq);
/* Route line to vector on the bootstrap CPU and unmask it. */
void io_apic_route_line(const io_apic_line_t *line, uint8_t vector);
void io_apic_mask_line(const io_apic_line_t *line);
void io_apic_route_legacy_irq(uint8_t irq, uint8_t vector);
void io_apic_mask_legacy_irq(uint8_t irq);
