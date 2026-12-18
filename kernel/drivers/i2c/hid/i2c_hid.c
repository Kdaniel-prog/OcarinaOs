/* HID over I2C v1.0, little-endian wire format on x86-64. */
#include "i2c_hid.h"
#include "core/boot_parameters.h"
#include "compatibility/linux/linux_uapi.h"
#include "hal/platform/serial.h"
#include <uacpi/uacpi.h>
#include <uacpi/utilities.h>

_Static_assert(sizeof(i2c_hid_descriptor_t) == 30, "HID descriptor length");

int i2c_hid_read_descriptor(i2c_client_t *client, uint16_t address, i2c_hid_descriptor_t *descriptor) {
    if (!client || !descriptor) return -EINVAL;
    uint8_t pointer[] = { (uint8_t)address, (uint8_t)(address >> 8) };
    i2c_hid_descriptor_t reply = {0};
    i2c_message_t messages[] = {
        { client->address, client->flags, sizeof(pointer), pointer },
        { client->address, client->flags | I2C_M_RD, sizeof(reply), (uint8_t *)&reply }
    };
    int result = i2c_transfer(client->adapter, messages, 2);
    if (result != 2) return result < 0 ? result : -EIO;
    if (reply.length != sizeof(reply) || reply.version != 0x0100 || !reply.report_length) return -EPROTO;
    *descriptor = reply;
    return 0;
}

static int descriptor_address(i2c_client_t *client, uint16_t *address) {
    static const uint8_t hid_uuid[] = {
        0xf7, 0xf6, 0xdf, 0x3c, 0x67, 0x42, 0x55, 0x45, 0xad, 0x05, 0xb3, 0x0a, 0x3d, 0x89, 0x38, 0xde
    };
    uacpi_object *arguments[] = {
        uacpi_object_create_buffer((uacpi_data_view){ .const_bytes = hid_uuid, .length = sizeof(hid_uuid) }),
        uacpi_object_create_integer(1), uacpi_object_create_integer(1),
        uacpi_object_create_package((uacpi_object_array){0})
    };
    uacpi_object_array input = { .objects = arguments, .count = 4 };
    uacpi_u64 value = 0;
    int result = -ENOMEM;
    if (arguments[0] && arguments[1] && arguments[2] && arguments[3]) {
        result = -ENODEV;
        if (uacpi_eval_integer(client->acpi_node, "_DSM", &input, &value) == UACPI_STATUS_OK && value <= UINT16_MAX) {
            *address = (uint16_t)value;
            result = 0;
        }
    }
    for (unsigned index = 0; index < input.count; index++)
        if (arguments[index]) uacpi_object_unref(arguments[index]);
    return result;
}

void i2c_hid_diagnose(i2c_client_t *client) {
    static const char *const identifiers[] = { "PNP0C50", "ACPI0C50", NULL };
    if (!boot_parameters_self_test("i2c-hid") || client->device.driver ||
        !uacpi_device_matches_pnp_id(client->acpi_node, identifiers)) return;
    uint16_t address;
    i2c_hid_descriptor_t descriptor;
    int result = descriptor_address(client, &address);
    if (!result) result = i2c_hid_read_descriptor(client, address, &descriptor);
    serial_puts("[I2C-HID] ");
    serial_puts(client->device.name);
    if (result) {
        serial_puts(" descriptor failed, errno ");
        serial_put_decimal((uint64_t)-result);
    } else {
        serial_puts(" descriptor OK ");
        serial_put_hex(descriptor.vendor, 4);
        serial_puts(":");
        serial_put_hex(descriptor.product, 4);
    }
    serial_puts("\n");
}
