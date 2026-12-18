/* kernel/net/core/network_device.c — /sys/class/net/<name>: the net class device of an interface (drivers/net net-sysfs.c formats). */
#include "network_interface.h"
#include "hal/platform/serial.h"
#include <stddef.h>

#define HEX_DIGITS_BYTE  2
#define HEX_DIGITS_FLAGS 4

static network_interface_t *interface_of(const void *object) {
    return (network_interface_t *)((char *)object - offsetof(network_interface_t, device));
}

static int decimal_line(text_t *text, uint64_t value) {
    text_append_decimal(text, value);
    text_append(text, "\n");
    return 0;
}

static int address_show(void *object, text_t *text) {
    const network_interface_t *interface = interface_of(object);
    for (int byte_index = 0; byte_index < MAC_ADDRESS_LENGTH; byte_index++) {
        if (byte_index) text_append(text, ":");
        text_append_hex(text, interface->mac_address[byte_index], HEX_DIGITS_BYTE, 0);
    }
    text_append(text, "\n");
    return 0;
}

static int address_length_show(void *object, text_t *text) { (void)object; return decimal_line(text, MAC_ADDRESS_LENGTH); }
static int index_show(void *object, text_t *text) { return decimal_line(text, (uint64_t)interface_of(object)->index); }
static int mtu_show(void *object, text_t *text) { return decimal_line(text, interface_of(object)->mtu); }
static int type_show(void *object, text_t *text) { return decimal_line(text, interface_of(object)->hardware_type); }
static int carrier_show(void *object, text_t *text) { return decimal_line(text, interface_of(object)->link.up ? 1 : 0); }

static int flags_show(void *object, text_t *text) {
    text_append(text, "0x");
    text_append_hex_short(text, network_interface_flags(interface_of(object)) & 0xFFFFu, 0);
    text_append(text, "\n");
    return 0;
}

/* RFC 2863 operstate as Linux names it; lo has no carrier detection and reads "unknown". */
static int operstate_show(void *object, text_t *text) {
    const network_interface_t *interface = interface_of(object);
    if (interface->hardware_type == ARPHRD_LOOPBACK) text_append(text, "unknown\n");
    else text_append(text, network_interface_is_running(interface) ? "up\n" : "down\n");
    return 0;
}

static void net_uevent(const device_t *device, text_t *environment) {
    const network_interface_t *interface = interface_of(device);
    text_append(environment, "INTERFACE=");
    text_append(environment, interface->name);
    text_append(environment, "\nIFINDEX=");
    text_append_decimal(environment, (uint64_t)interface->index);
    text_append(environment, "\n");
}

static const device_attribute_t address_attribute = { "address", SYSFS_READ_ONLY, address_show, NULL };
static const device_attribute_t address_length_attribute = { "addr_len", SYSFS_READ_ONLY, address_length_show, NULL };
static const device_attribute_t index_attribute = { "ifindex", SYSFS_READ_ONLY, index_show, NULL };
static const device_attribute_t link_index_attribute = { "iflink", SYSFS_READ_ONLY, index_show, NULL };
static const device_attribute_t mtu_attribute = { "mtu", SYSFS_READ_ONLY, mtu_show, NULL };
static const device_attribute_t type_attribute = { "type", SYSFS_READ_ONLY, type_show, NULL };
static const device_attribute_t flags_attribute = { "flags", SYSFS_READ_ONLY, flags_show, NULL };
static const device_attribute_t carrier_attribute = { "carrier", SYSFS_READ_ONLY, carrier_show, NULL };
static const device_attribute_t operstate_attribute = { "operstate", SYSFS_READ_ONLY, operstate_show, NULL };
static const device_attribute_t *const net_attributes[] = {
    &address_attribute, &address_length_attribute, &index_attribute, &link_index_attribute, &mtu_attribute,
    &type_attribute, &flags_attribute, &carrier_attribute, &operstate_attribute, NULL,
};

static const device_class_t net_class = { .name = "net", .uevent = net_uevent, .device_attributes = net_attributes };

void network_interface_device_add(network_interface_t *interface) {
    text_t name = TEXT_INITIALIZER(interface->device.name);
    text_append(&name, interface->name);
    interface->device.parent = interface->hardware_type == ARPHRD_LOOPBACK ? NULL : device_probing();
    interface->device.class = &net_class;
    if (!device_add(&interface->device)) serial_puts("[NET] /sys/class/net entry not created\n");
}
