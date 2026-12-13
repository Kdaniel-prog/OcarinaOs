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

void     local_apic_send_ipi(uint32_t destination_apic_id, uint8_t vector);
/* NMI to every other CPU (panic stop); does nothing before the LAPIC is mapped. */
void     local_apic_send_nmi_to_others(void);

/* Calibration: count down from the maximum (divide by 16, interrupt masked) and read how far it got. */
void     local_apic_timer_start_counting(void);
uint32_t local_apic_timer_elapsed_counts(void);

/* One-shot timer on vector: a count (divide by 16) or, in TSC-deadline mode, an absolute TSC value; 0 disarms it. */
void     local_apic_timer_set_one_shot(uint8_t vector, int tsc_deadline_mode);
void     local_apic_timer_arm_counts(uint32_t counts);
void     local_apic_timer_arm_tsc_deadline(uint64_t tsc_value);
