/* kernel/drivers/i2c/i2c_core.c — the i2c bus in the driver model: adapters, ACPI clients and transfer checks (see docs/drivers/i2c.md). */
#include "i2c_acpi.h"
#include "drivers/i2c/hid/i2c_hid.h"
#include "hal/platform/acpi/interpreter/acpi_interpreter.h"
#include "mm/heap/heap.h"
#include "lib/data_structures/id_table.h"
#include "lib/text/text.h"
#include "compatibility/linux/linux_uapi.h"
#include "hal/platform/serial.h"
#include <uacpi/utilities.h>
#include <stddef.h>

#define ADDRESS_HEX_DIGITS 2

static const char adapter_type[] = "i2c_adapter";
static const char client_type[] = "i2c_client";
static id_table_t adapter_numbers = ID_TABLE_INITIALIZER(0);

static int is_client(const device_t *device) { return device->type_name == client_type; }
static i2c_client_t *client_of(const device_t *device) { return (i2c_client_t *)device; }
static i2c_adapter_t *adapter_of(const device_t *device) { return (i2c_adapter_t *)device; }

/* Drivers list ACPI IDs; a client matches on its _HID or any _CID, like acpi_match_device. */
static const void *i2c_match(const device_t *device, const device_driver_t *driver) {
    if (!is_client(device) || !driver->identifiers) return NULL;
    return uacpi_device_matches_pnp_id(client_of(device)->acpi_node, driver->identifiers) ? driver->identifiers : NULL;
}

static void i2c_uevent(const device_t *device, text_t *environment) {
    if (!is_client(device)) return;
    text_append(environment, "MODALIAS=");
    acpi_bus_modalias(client_of(device)->firmware_device, environment);
    text_append(environment, "\n");
}

bus_type_t i2c_bus_type = { .name = "i2c", .match = i2c_match, .uevent = i2c_uevent };

static int adapter_name_show(void *object, text_t *text) { return text_append_line(text, adapter_of(object)->name); }
static int client_name_show(void *object, text_t *text) { return text_append_line(text, client_of(object)->firmware_device->name); }

static int client_modalias_show(void *object, text_t *text) {
    acpi_bus_modalias(client_of(object)->firmware_device, text);
    text_append(text, "\n");
    return 0;
}

static const device_attribute_t adapter_name_attribute = { "name", SYSFS_READ_ONLY, adapter_name_show, NULL };
static const device_attribute_t client_name_attribute = { "name", SYSFS_READ_ONLY, client_name_show, NULL };
static const device_attribute_t client_modalias_attribute = { "modalias", SYSFS_READ_ONLY, client_modalias_show, NULL };
static const device_attribute_t *const adapter_attributes[] = { &adapter_name_attribute, NULL };
static const device_attribute_t *const client_attributes[] = { &client_name_attribute, &client_modalias_attribute, NULL };

static void client_release(device_t *device) { kfree(client_of(device)); }

void i2c_initialize(void) {
    if (!bus_register(&i2c_bus_type)) serial_puts("[I2C] /sys/bus/i2c not created\n");
    if (acpi_interpreter_ready()) i2c_acpi_scan();
}

static void client_log(const i2c_client_t *client) {
    serial_puts("[I2C] ");
    serial_puts(client->adapter->device.name);
    serial_puts(": client ");
    serial_puts(client->device.name);
    serial_puts(client->flags & I2C_M_TEN ? " at 10-bit address 0x" : " at 0x");
    serial_put_hex(client->address, ADDRESS_HEX_DIGITS);
    serial_puts("\n");
}

static void clients_add(i2c_adapter_t *adapter) {
    i2c_client_t *client = i2c_acpi_clients_create(adapter);
    while (client) {
        i2c_client_t *next = client->adapter_next;
        client->device.parent = &adapter->device;
        client->device.bus = &i2c_bus_type;
        client->device.type_name = client_type;
        client->device.attributes = client_attributes;
        client->device.release = client_release;
        device_add(&client->device);
        client_log(client);
        i2c_hid_diagnose(client);
        client = next;
    }
}

int i2c_adapter_register(i2c_adapter_t *adapter, device_t *parent) {
    if (!id_table_allocate(&adapter_numbers, adapter, &adapter->number)) return -ENOMEM;
    text_t name = TEXT_INITIALIZER(adapter->device.name);
    text_append(&name, "i2c-");
    text_append_decimal(&name, adapter->number);
    adapter->device.parent = parent;
    adapter->device.bus = &i2c_bus_type;
    adapter->device.type_name = adapter_type;
    adapter->device.attributes = adapter_attributes;
    adapter->lock = (sleep_lock_t)SLEEP_LOCK_INITIALIZER;
    device_add(&adapter->device);
    clients_add(adapter);
    return 0;
}

void i2c_adapter_unregister(i2c_adapter_t *adapter) {
    uint32_t number = adapter->number;
    device_remove(&adapter->device);   // the clients are its children and go first
    id_table_remove(&adapter_numbers, number);
}

/* Linux i2c_transfer and i2c_check_for_quirks: the adapter only sees well-formed messages. */
static int messages_valid(const i2c_message_t *messages, uint32_t count) {
    if (!messages || count == 0 || count > I2C_TRANSFER_MESSAGE_LIMIT) return -EINVAL;
    for (uint32_t index = 0; index < count; index++) {
        const i2c_message_t *message = &messages[index];
        if (message->flags & ~(I2C_M_RD | I2C_M_TEN)) return -EOPNOTSUPP;
        uint16_t limit = message->flags & I2C_M_TEN ? I2C_TEN_BIT_ADDRESS_LIMIT : I2C_SEVEN_BIT_ADDRESS_LIMIT;
        if (message->address > limit) return -EINVAL;
        if (message->length == 0) return -EOPNOTSUPP;
        if (!message->buffer) return -EINVAL;
    }
    return 0;
}

int i2c_transfer(i2c_adapter_t *adapter, i2c_message_t *messages, uint32_t count) {
    if (!adapter || !adapter->transfer) return -ENODEV;
    int valid = messages_valid(messages, count);
    if (valid < 0) return valid;
    sleep_lock_acquire(&adapter->lock);
    int result = adapter->transfer(adapter, messages, count);
    sleep_lock_release(&adapter->lock);
    return result;
}
