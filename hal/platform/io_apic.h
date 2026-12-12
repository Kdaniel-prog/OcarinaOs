/* hal/platform/io_apic.h — IOAPIC routing of legacy ISA IRQs, replaces the 8259 PIC (see docs/drivers/platform.md). */
#pragma once
#include <stdint.h>

/* Mask the 8259 PIC and every IOAPIC input; needs acpi_initialize() and the bootstrap LAPIC. */
void io_apic_initialize(void);
/* Route ISA IRQ irq (after MADT overrides) to vector on the bootstrap CPU and unmask it. */
void io_apic_route_legacy_irq(uint8_t irq, uint8_t vector);
void io_apic_mask_legacy_irq(uint8_t irq);
