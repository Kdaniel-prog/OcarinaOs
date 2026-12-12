/* hal/platform/system_timer.c — system tick source selection; see docs/drivers/platform.md. */
#include "system_timer.h"
#include "pit.h"
#include "io_apic.h"
#include "serial.h"
#include "cpu/idt.h"
#include "cpu/local_apic.h"
#include <stddef.h>

#define PIT_IRQ                 0
#define CALIBRATION_TICKS       10

volatile uint64_t tick_count = 0;

static void system_timer_tick(void *context) {
    (void)context;
    tick_count++;
}

void system_timer_initialize(void) {
    uint8_t pit_vector = IDT_VECTOR_LEGACY_IRQ_BASE + PIT_IRQ;
    idt_register_handler(pit_vector, system_timer_tick, NULL);
    pit_init(SYSTEM_TIMER_FREQUENCY_HZ);
    io_apic_route_legacy_irq(PIT_IRQ, pit_vector);

    uint32_t local_apic_ticks_per_period = local_apic_timer_calibrate(&tick_count, CALIBRATION_TICKS);
    if (!local_apic_ticks_per_period) {
        serial_puts("[APIC] LAPIC timer calibration failed, the PIT stays the system tick\n");
        return;
    }
    io_apic_mask_legacy_irq(PIT_IRQ);
    idt_register_handler(IDT_VECTOR_LOCAL_APIC_TIMER, system_timer_tick, NULL);
    local_apic_timer_start_periodic(IDT_VECTOR_LOCAL_APIC_TIMER, local_apic_ticks_per_period);
    serial_puts("[APIC] LAPIC timer calibrated: ");
    serial_put_decimal(local_apic_ticks_per_period);
    serial_puts(" counts per tick, system tick moved off the PIT\n");
}
