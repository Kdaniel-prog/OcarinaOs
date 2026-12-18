/* kernel/hal/platform/time/hpet.c — HPET main counter (IA-PC HPET specification 1.0a); see docs/kernel/scheduler.md. */
#include "hpet.h"
#include "hal/platform/acpi/acpi.h"
#include "hal/platform/serial.h"
#include "mm/virtual/vmm.h"

#define HPET_REGISTER_WINDOW            0x400
#define HPET_REGISTER_CAPABILITIES      0x000
#define HPET_REGISTER_CONFIGURATION     0x010
#define HPET_REGISTER_MAIN_COUNTER      0x0F0
#define HPET_CAPABILITY_64_BIT_COUNTER  (1ULL << 13)
#define HPET_PERIOD_SHIFT               32
#define HPET_PERIOD_MAXIMUM_FEMTOSECONDS 100000000ULL   /* the specification caps the period at 100 ns */
#define HPET_CONFIGURATION_ENABLE       1ULL

static volatile uint64_t *hpet_registers;
static uint64_t counter_period_femtoseconds;

static uint64_t hpet_read(uint32_t register_offset) {
    return hpet_registers[register_offset / sizeof(uint64_t)];
}

static void hpet_write(uint32_t register_offset, uint64_t value) {
    hpet_registers[register_offset / sizeof(uint64_t)] = value;
}

int hpet_initialize(void) {
    uint64_t physical_address = acpi_platform()->hpet_physical_address;
    if (!physical_address) return 0;
    hpet_registers = (volatile uint64_t *)vmm_map_mmio(physical_address, HPET_REGISTER_WINDOW);
    if (!hpet_registers) return 0;
    uint64_t capabilities = hpet_read(HPET_REGISTER_CAPABILITIES);
    counter_period_femtoseconds = capabilities >> HPET_PERIOD_SHIFT;
    if (!(capabilities & HPET_CAPABILITY_64_BIT_COUNTER) || !counter_period_femtoseconds ||
        counter_period_femtoseconds > HPET_PERIOD_MAXIMUM_FEMTOSECONDS) {
        serial_puts("[HPET] no usable 64-bit main counter\n");
        return 0;
    }
    hpet_write(HPET_REGISTER_CONFIGURATION, hpet_read(HPET_REGISTER_CONFIGURATION) | HPET_CONFIGURATION_ENABLE);
    serial_puts("[HPET] main counter running, period ");
    serial_put_decimal(counter_period_femtoseconds);
    serial_puts(" fs\n");
    return 1;
}

void hpet_resume(void) {
    if (counter_period_femtoseconds) hpet_write(HPET_REGISTER_CONFIGURATION, hpet_read(HPET_REGISTER_CONFIGURATION) | HPET_CONFIGURATION_ENABLE);
}

uint64_t hpet_read_counter(void) {
    return hpet_read(HPET_REGISTER_MAIN_COUNTER);
}

uint64_t hpet_period_femtoseconds(void) {
    return counter_period_femtoseconds;
}
