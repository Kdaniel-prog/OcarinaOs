/* hal/platform/acpi_bus.h — the acpi bus: one device per ACPI namespace device with a _HID (see docs/drivers/driver-model.md). */
#pragma once
#include "acpi_interpreter.h"
#include "device/device.h"

/* Drivers list their _HID strings, NULL-terminated, as identifiers. */
extern bus_type_t acpi_bus_type;

/* After acpi_interpreter_initialize(): adds the namespace devices below /sys/devices/LNXSYSTM:00. */
void acpi_bus_initialize(void);
