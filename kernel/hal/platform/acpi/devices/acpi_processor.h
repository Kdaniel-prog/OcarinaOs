/* kernel/hal/platform/acpi/devices/acpi_processor.h — ACPI processor objects and ACPI0007 devices mapped to CPU indexes through the MADT (see docs/drivers/platform.md). */
#pragma once
#include <stdint.h>
#include <uacpi/namespace.h>

#define ACPI_PROCESSOR_NONE (-1)

/* CPU index of a Processor object or ACPI0007 device (its ACPI processor UID in the MADT), or ACPI_PROCESSOR_NONE. */
int  acpi_processor_cpu_index(uacpi_namespace_node *node);
/* The processor node of an online CPU, or NULL; needs the interpreter. */
uacpi_namespace_node *acpi_processor_node(uint32_t cpu);
