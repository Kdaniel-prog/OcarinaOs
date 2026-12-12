/* hal/cpu/local_apic.h — per-CPU Local APIC: enable, EOI, IPIs, calibrated timer (see docs/drivers/platform.md). */
#pragma once
#include <stdint.h>

/* Map the LAPIC registers (address from the MADT) and enable the bootstrap CPU's LAPIC. */
void local_apic_initialize_bootstrap(uint64_t physical_address);
/* Enable the LAPIC of the calling application processor; the registers are already mapped. */
void local_apic_initialize_application_processor(void);

uint32_t local_apic_id(void);
uint32_t local_apic_bootstrap_id(void);   /* destination of IOAPIC and MSI interrupts */
void     local_apic_end_of_interrupt(void);

/* Count LAPIC timer ticks across reference_ticks ticks of *reference_counter; returns ticks per reference tick. */
uint32_t local_apic_timer_calibrate(volatile uint64_t *reference_counter, uint32_t reference_ticks);
void     local_apic_timer_start_periodic(uint8_t vector, uint32_t initial_count);
