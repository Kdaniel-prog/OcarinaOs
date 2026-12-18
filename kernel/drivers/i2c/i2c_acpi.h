/* kernel/drivers/i2c/i2c_acpi.h — between the I2C core files: the ACPI connection table (see docs/drivers/i2c.md). */
#pragma once
#include "i2c.h"
#include "hal/platform/acpi/acpi_bus.h"

/* Walks the namespace once and records every present device's first I2cSerialBus connection by controller node. */
void i2c_acpi_scan(void);
/* New, not yet added clients for the connections that name adapter->acpi_node, linked through adapter_next. */
i2c_client_t *i2c_acpi_clients_create(i2c_adapter_t *adapter);
