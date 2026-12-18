/* kernel/hal/cpu/interrupts/local_apic.h — per-CPU Local APIC: enable, EOI, IPIs, calibrated timer (see docs/drivers/platform.md). */
#pragma once
#include <stdint.h>

/* Map the LAPIC registers (address from the MADT) and enable the bootstrap CPU's LAPIC. */
void local_apic_initialize_bootstrap(uint64_t physical_address);
/* Enable the LAPIC of the calling application processor; the registers are already mapped. */
void local_apic_initialize_application_processor(void);
/* The bootstrap CPU after S3: the same setup again (the firmware left the LAPIC in its reset state). */
void local_apic_resume(void);

uint32_t local_apic_id(void);
uint32_t local_apic_bootstrap_id(void);   /* destination of IOAPIC and MSI interrupts */
void     local_apic_end_of_interrupt(void);

void     local_apic_send_ipi(uint32_t destination_apic_id, uint8_t vector);
void     local_apic_send_nmi(uint32_t destination_apic_id);   /* reaches a CPU even with interrupts off (panic, kexec) */
/* CPU online (Intel MP specification B.4): INIT resets the CPU, STARTUP starts it in real mode at start_page (below 1 MiB). */
void     local_apic_send_init(uint32_t destination_apic_id);
void     local_apic_send_startup(uint32_t destination_apic_id, uint64_t start_page);

/* Calibration: count down from the maximum (divide by 16, interrupt masked) and read how far it got. */
void     local_apic_timer_start_counting(void);
uint32_t local_apic_timer_elapsed_counts(void);

/* One-shot timer on vector: a count (divide by 16) or, in TSC-deadline mode, an absolute TSC value; 0 disarms it. */
void     local_apic_timer_set_one_shot(uint8_t vector, int tsc_deadline_mode);
void     local_apic_timer_arm_counts(uint32_t counts);
void     local_apic_timer_arm_tsc_deadline(uint64_t tsc_value);

/* The calling CPU's LVT thermal sensor entry (Intel SDM vol. 3 section 11.5.1): firmware's setting, then the throttle interrupt. */
uint32_t local_apic_thermal_entry(void);
void     local_apic_set_thermal_entry(uint32_t entry);
