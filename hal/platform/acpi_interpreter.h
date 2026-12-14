/* hal/platform/acpi_interpreter.h — the uACPI AML interpreter: namespace at boot, _PRT routing of PCI INTx pins (see docs/drivers/platform.md). */
#pragma once
#include "io_apic.h"
#include "bus/pci.h"

/* Loads the DSDT and SSDTs, selects the IOAPIC interrupt model (\_PIC(1)) and runs _STA/_INI; after pci_initialize(). */
void acpi_interpreter_initialize(void);
/* The kernel services thread runs deferred AML work (Notify handlers) here. */
void acpi_interpreter_run_work(void);
/* Fills line with the IOAPIC input of the device's INTx pin from the _PRT tables; returns 0 when ACPI does not describe it. */
int  acpi_pci_interrupt_line(const pci_device_t *device, io_apic_line_t *line);

/* Between the interpreter files: set once the namespace is initialized. */
int  acpi_interpreter_ready(void);
