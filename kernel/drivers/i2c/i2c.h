/* kernel/drivers/i2c/i2c.h — the I2C bus: adapters, ACPI-enumerated clients and transfers (see docs/drivers/i2c.md). */
#pragma once
#include <stdint.h>
#include "device/device.h"
#include "lib/locks/sleep_lock.h"

/* struct i2c_msg flags (include/uapi/linux/i2c.h). */
#define I2C_M_RD   0x0001
#define I2C_M_TEN  0x0010

#define I2C_SEVEN_BIT_ADDRESS_LIMIT 0x7F
#define I2C_TEN_BIT_ADDRESS_LIMIT   0x3FF
#define I2C_TRANSFER_MESSAGE_LIMIT  42      /* Linux I2C_RDWR_IOCTL_MAX_MSGS */
#define I2C_STANDARD_MODE_HERTZ     100000
#define I2C_FAST_MODE_HERTZ         400000

/* Same layout as Linux struct i2c_msg. */
typedef struct {
    uint16_t address;
    uint16_t flags;
    uint16_t length;
    uint8_t *buffer;
} i2c_message_t;

typedef struct i2c_adapter i2c_adapter_t;

/* Runs with the adapter lock held; returns the message count or a Linux I2C fault code (Documentation/i2c/fault-codes.rst). */
typedef int (*i2c_transfer_function_t)(i2c_adapter_t *adapter, i2c_message_t *messages, uint32_t count);

struct i2c_adapter {
    device_t                 device;           /* i2c-<number> on the i2c bus */
    const char              *name;
    i2c_transfer_function_t  transfer;
    void                    *acpi_node;        /* the controller's namespace node: its clients name it in I2cSerialBus */
    uint32_t                 number;
    sleep_lock_t             lock;             /* one transfer at a time; suspend holds it too */
};

/* An ACPI device with an I2cSerialBus connection (ACPI 6.5 section 6.4.3.8.2.1). */
typedef struct i2c_client {
    device_t           device;            /* i2c-<ACPI name> below its adapter */
    i2c_adapter_t     *adapter;
    void              *acpi_node;
    device_t          *firmware_device;   /* its acpi bus device: name and modalias */
    uint16_t           address;
    uint16_t           flags;             /* I2C_M_TEN for 10-bit targets */
    struct i2c_client *adapter_next;
} i2c_client_t;

extern bus_type_t i2c_bus_type;

/* Registers the i2c bus and records every ACPI I2C connection by controller; after acpi_bus_initialize(). */
void i2c_initialize(void);
/* Adds i2c-<number> below parent and the ACPI clients that name adapter->acpi_node; 0 or -errno. */
int  i2c_adapter_register(i2c_adapter_t *adapter, device_t *parent);
/* Removes the clients, then the adapter; the adapter's driver has stopped its transfers first. */
void i2c_adapter_unregister(i2c_adapter_t *adapter);
/* Validates and runs one combined transfer (repeated START between messages, STOP at the end); count or -errno. */
int  i2c_transfer(i2c_adapter_t *adapter, i2c_message_t *messages, uint32_t count);
/* The slowest connection speed the ACPI clients of controller_node ask for, 0 without clients (Linux i2c_acpi_find_bus_speed). */
uint32_t i2c_acpi_bus_speed(void *controller_node);
