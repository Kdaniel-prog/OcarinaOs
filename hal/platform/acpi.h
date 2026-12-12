/* hal/platform/acpi.h — ACPI static tables: MADT, FADT, MCFG, HPET; power off and reset (see docs/drivers/platform.md). */
#pragma once
#include <stdint.h>

#define ACPI_MAXIMUM_PROCESSORS  64
#define ACPI_MAXIMUM_IO_APICS    8
#define ACPI_MAXIMUM_OVERRIDES   16
#define ACPI_MAXIMUM_ECAM_REGIONS 4

/* Interrupt source override flags (MPS INTI flags). */
#define ACPI_POLARITY_MASK       0x3
#define ACPI_POLARITY_ACTIVE_LOW 0x3
#define ACPI_TRIGGER_MASK        0xC
#define ACPI_TRIGGER_LEVEL       0xC

typedef struct {
    uint32_t processor_uid;
    uint32_t apic_id;
} acpi_processor_t;

typedef struct {
    uint8_t  id;
    uint32_t physical_address;
    uint32_t global_interrupt_base;
} acpi_io_apic_t;

typedef struct {
    uint8_t  source_irq;
    uint32_t global_interrupt;
    uint16_t flags;
} acpi_interrupt_override_t;

typedef struct {
    uint64_t physical_address;
    uint16_t segment;
    uint8_t  start_bus;
    uint8_t  end_bus;
} acpi_ecam_region_t;

typedef struct {
    uint64_t local_apic_physical_address;
    int      processor_count;
    acpi_processor_t processors[ACPI_MAXIMUM_PROCESSORS];
    int      io_apic_count;
    acpi_io_apic_t io_apics[ACPI_MAXIMUM_IO_APICS];
    int      override_count;
    acpi_interrupt_override_t overrides[ACPI_MAXIMUM_OVERRIDES];
    int      ecam_region_count;
    acpi_ecam_region_t ecam_regions[ACPI_MAXIMUM_ECAM_REGIONS];
    uint64_t hpet_physical_address;
} acpi_platform_t;

/* Parse the tables once at boot; returns 0 if no usable RSDP/MADT was found. */
int acpi_initialize(void);
const acpi_platform_t *acpi_platform(void);

/* Enter S5 through the FADT PM1 control registers; returns only on failure. */
void acpi_power_off(void);
/* Reset through the FADT reset register, then the 8042 reset line; never returns. */
void acpi_reset(void);
