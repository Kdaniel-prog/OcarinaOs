/* kernel/hal/platform/acpi/acpi_bus.h — the acpi bus: one device per ACPI namespace device with a _HID (see docs/drivers/driver-model.md). */
#pragma once
#include "hal/platform/acpi/interpreter/acpi_interpreter.h"
#include "device/device.h"
#include <uacpi/namespace.h>

/* Drivers list their _HID strings, NULL-terminated, as identifiers. */
extern bus_type_t acpi_bus_type;

/* After acpi_interpreter_initialize(): adds the namespace devices below /sys/devices/LNXSYSTM:00. */
void acpi_bus_initialize(void);
/* The namespace node of a device on the acpi bus (what a driver's probe works on). */
uacpi_namespace_node *acpi_bus_node(const device_t *device);
/* Appends "acpi:<HID>:<CID>:...:", the MODALIAS of the device and of the I2C client it describes. */
void acpi_bus_modalias(const device_t *device, text_t *text);
/* The device added for a namespace node with a _HID, NULL for any other node. */
device_t *acpi_bus_device(uacpi_namespace_node *node);
