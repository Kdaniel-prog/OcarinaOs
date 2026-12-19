/* kernel/drivers/usb/usb_bus.c — the usb bus in the driver model: devices, interfaces, sysfs attributes, uevents, class driver binding. */
#include "usb.h"
#include "drivers/usb/hid/usb_hid.h"
#include "usb_hub.h"
#include "drivers/usb/storage/usb_storage.h"
#include "drivers/usb/stream/usb_stream_self_test.h"
#include "drivers/bluetooth/bluetooth.h"
#include "drivers/audio/usb/usb_audio_driver.h"
#include "drivers/camera/uvc/uvc_driver.h"
#include "hal/platform/serial.h"
#include <stddef.h>

#define ENODEV               19
#define USB_ROOT_HUB_LIMIT   8
#define HEX_DIGITS_BYTE      2
#define HEX_DIGITS_WORD      4

/* Linux driver names, so udev rules and lsusb -t read the same. */
typedef struct {
    const usb_class_driver_t *class_driver;
    device_driver_t           driver;
} usb_bus_driver_t;

static const char usb_device_type[] = "usb_device";
static const char usb_interface_type[] = "usb_interface";
static device_t root_hubs[USB_ROOT_HUB_LIMIT];

static usb_device_t *usb_device_of(const device_t *device) { return (usb_device_t *)((char *)device - offsetof(usb_device_t, device)); }
static usb_interface_t *usb_interface_of(const device_t *device) {
    return (usb_interface_t *)((char *)device - offsetof(usb_interface_t, device));
}

static const void *usb_match(const device_t *device, const device_driver_t *driver) {
    if (device->type_name != usb_interface_type) return NULL;
    const usb_class_driver_t *class_driver = driver->identifiers;
    return usb_interface_of(device)->descriptor.interface_class == class_driver->interface_class ? class_driver : NULL;
}

static int usb_probe(device_t *device) {
    const usb_class_driver_t *class_driver = device->match;
    usb_interface_t *interface = usb_interface_of(device);
    device->driver_data = class_driver->probe(interface->usb_device, interface);
    return device->driver_data ? 0 : -ENODEV;
}

static void usb_remove(device_t *device) {
    ((const usb_class_driver_t *)device->match)->disconnect(device->driver_data);
}

#define USB_BUS_DRIVER(class_driver_object, linux_name) \
    { &(class_driver_object), { .name = (linux_name), .bus = &usb_bus_type, .identifiers = &(class_driver_object), \
                                .probe = usb_probe, .remove = usb_remove } }

/* ── uevents (drivers/usb/core/usb.c usb_dev_uevent, message.c usb_if_uevent) ── */

static void product_and_type(const usb_device_descriptor_t *descriptor, text_t *environment) {
    text_append(environment, "PRODUCT=");
    text_append_hex_short(environment, descriptor->vendor_id, 0);
    text_append(environment, "/");
    text_append_hex_short(environment, descriptor->product_id, 0);
    text_append(environment, "/");
    text_append_hex_short(environment, descriptor->device_version, 0);
    text_append(environment, "\nTYPE=");
    text_append_decimal(environment, descriptor->device_class);
    text_append(environment, "/");
    text_append_decimal(environment, descriptor->device_subclass);
    text_append(environment, "/");
    text_append_decimal(environment, descriptor->device_protocol);
    text_append(environment, "\n");
}

static void modalias(const usb_interface_t *interface, text_t *text) {
    const usb_device_descriptor_t *descriptor = &interface->usb_device->descriptor;
    const usb_interface_descriptor_t *interface_descriptor = &interface->descriptor;
    text_append(text, "usb:v");
    text_append_hex(text, descriptor->vendor_id, HEX_DIGITS_WORD, 1);
    text_append(text, "p");
    text_append_hex(text, descriptor->product_id, HEX_DIGITS_WORD, 1);
    text_append(text, "d");
    text_append_hex(text, descriptor->device_version, HEX_DIGITS_WORD, 1);
    const uint8_t fields[] = { descriptor->device_class, descriptor->device_subclass, descriptor->device_protocol,
                               interface_descriptor->interface_class, interface_descriptor->interface_subclass,
                               interface_descriptor->interface_protocol, interface_descriptor->interface_number };
    static const char *const prefixes[] = { "dc", "dsc", "dp", "ic", "isc", "ip", "in" };
    for (unsigned index = 0; index < sizeof(fields); index++) {
        text_append(text, prefixes[index]);
        text_append_hex(text, fields[index], HEX_DIGITS_BYTE, 1);
    }
}

static void usb_uevent(const device_t *device, text_t *environment) {
    if (device->type_name == usb_device_type) { product_and_type(&usb_device_of(device)->descriptor, environment); return; }
    const usb_interface_t *interface = usb_interface_of(device);
    product_and_type(&interface->usb_device->descriptor, environment);
    text_append(environment, "INTERFACE=");
    text_append_decimal(environment, interface->descriptor.interface_class);
    text_append(environment, "/");
    text_append_decimal(environment, interface->descriptor.interface_subclass);
    text_append(environment, "/");
    text_append_decimal(environment, interface->descriptor.interface_protocol);
    text_append(environment, "\nMODALIAS=");
    modalias(interface, environment);
    text_append(environment, "\n");
}

static bus_type_t usb_bus_type = { .name = "usb", .match = usb_match, .uevent = usb_uevent };

static usb_bus_driver_t usb_bus_drivers[] = {
    USB_BUS_DRIVER(usb_hub_driver, "hub"),
    USB_BUS_DRIVER(usb_hid_driver, "usbhid"),
    USB_BUS_DRIVER(usb_storage_driver, "usb-storage"),
    USB_BUS_DRIVER(bluetooth_usb_driver, "btusb"),
    USB_BUS_DRIVER(usb_stream_self_test_driver, "usb-stream-self-test"),
    USB_BUS_DRIVER(usb_audio_driver, "snd-usb-audio"),
    USB_BUS_DRIVER(uvc_driver, "uvcvideo"),
};
#define USB_BUS_DRIVER_COUNT (sizeof(usb_bus_drivers) / sizeof(usb_bus_drivers[0]))

/* ── sysfs attributes (drivers/usb/core/sysfs.c formats) ─────────────── */

static int hex_line(text_t *text, uint32_t value, int digits) {
    text_append_hex(text, value, digits, 0);
    text_append(text, "\n");
    return 0;
}

static int decimal_line(text_t *text, uint32_t value) {
    text_append_decimal(text, value);
    text_append(text, "\n");
    return 0;
}

static const char *speed_text(uint8_t speed) {
    switch (speed) {
    case XHCI_SPEED_LOW:  return "1.5";
    case XHCI_SPEED_FULL: return "12";
    case XHCI_SPEED_HIGH: return "480";
    default:              return "5000";
    }
}

static int id_vendor_show(void *object, text_t *text) { return hex_line(text, usb_device_of(object)->descriptor.vendor_id, HEX_DIGITS_WORD); }
static int id_product_show(void *object, text_t *text) { return hex_line(text, usb_device_of(object)->descriptor.product_id, HEX_DIGITS_WORD); }
static int bcd_device_show(void *object, text_t *text) { return hex_line(text, usb_device_of(object)->descriptor.device_version, HEX_DIGITS_WORD); }
static int device_class_show(void *object, text_t *text) { return hex_line(text, usb_device_of(object)->descriptor.device_class, HEX_DIGITS_BYTE); }
static int busnum_show(void *object, text_t *text) { return decimal_line(text, (uint32_t)xhci_controller_number(usb_device_of(object)->controller)); }
static int devnum_show(void *object, text_t *text) { return decimal_line(text, usb_device_of(object)->slot_id); }
static int speed_show(void *object, text_t *text) {
    text_append(text, speed_text(usb_device_of(object)->location.speed));
    text_append(text, "\n");
    return 0;
}

static int interface_number_show(void *object, text_t *text) { return hex_line(text, usb_interface_of(object)->descriptor.interface_number, HEX_DIGITS_BYTE); }
static int interface_class_show(void *object, text_t *text) { return hex_line(text, usb_interface_of(object)->descriptor.interface_class, HEX_DIGITS_BYTE); }
static int interface_subclass_show(void *object, text_t *text) { return hex_line(text, usb_interface_of(object)->descriptor.interface_subclass, HEX_DIGITS_BYTE); }
static int interface_protocol_show(void *object, text_t *text) { return hex_line(text, usb_interface_of(object)->descriptor.interface_protocol, HEX_DIGITS_BYTE); }
static int modalias_show(void *object, text_t *text) {
    modalias(usb_interface_of(object), text);
    text_append(text, "\n");
    return 0;
}

static const device_attribute_t id_vendor_attribute = { "idVendor", SYSFS_READ_ONLY, id_vendor_show, NULL };
static const device_attribute_t id_product_attribute = { "idProduct", SYSFS_READ_ONLY, id_product_show, NULL };
static const device_attribute_t bcd_device_attribute = { "bcdDevice", SYSFS_READ_ONLY, bcd_device_show, NULL };
static const device_attribute_t device_class_attribute = { "bDeviceClass", SYSFS_READ_ONLY, device_class_show, NULL };
static const device_attribute_t busnum_attribute = { "busnum", SYSFS_READ_ONLY, busnum_show, NULL };
static const device_attribute_t devnum_attribute = { "devnum", SYSFS_READ_ONLY, devnum_show, NULL };
static const device_attribute_t speed_attribute = { "speed", SYSFS_READ_ONLY, speed_show, NULL };
static const device_attribute_t *const usb_device_attributes[] = {
    &id_vendor_attribute, &id_product_attribute, &bcd_device_attribute, &device_class_attribute,
    &busnum_attribute, &devnum_attribute, &speed_attribute, NULL,
};

static const device_attribute_t interface_number_attribute = { "bInterfaceNumber", SYSFS_READ_ONLY, interface_number_show, NULL };
static const device_attribute_t interface_class_attribute = { "bInterfaceClass", SYSFS_READ_ONLY, interface_class_show, NULL };
static const device_attribute_t interface_subclass_attribute = { "bInterfaceSubClass", SYSFS_READ_ONLY, interface_subclass_show, NULL };
static const device_attribute_t interface_protocol_attribute = { "bInterfaceProtocol", SYSFS_READ_ONLY, interface_protocol_show, NULL };
static const device_attribute_t modalias_attribute = { "modalias", SYSFS_READ_ONLY, modalias_show, NULL };
static const device_attribute_t *const usb_interface_attributes[] = {
    &interface_number_attribute, &interface_class_attribute, &interface_subclass_attribute, &interface_protocol_attribute,
    &modalias_attribute, NULL,
};

/* ── Devices ─────────────────────────────────────────────────────────── */

/* usb<N>: the controller's root hub, below its PCI function. */
static device_t *root_hub(xhci_controller_t *controller) {
    int number = xhci_controller_number(controller);
    if (number > USB_ROOT_HUB_LIMIT) return NULL;
    device_t *hub = &root_hubs[number - 1];
    if (hub->name[0]) return hub;
    text_t name = TEXT_INITIALIZER(hub->name);
    text_append(&name, "usb");
    text_append_decimal(&name, (uint64_t)number);
    hub->parent = xhci_controller_device(controller);
    device_add(hub);
    return hub;
}

/* "<bus>-<port>" on a root port, "<parent>.<port>" behind a hub. */
static void device_name(const usb_device_t *device, text_t *name) {
    if (device->parent) { text_append(name, device->parent->device.name); text_append(name, "."); }
    else { text_append_decimal(name, (uint64_t)xhci_controller_number(device->controller)); text_append(name, "-"); }
    text_append_decimal(name, device->port);
}

void usb_bus_device_add(usb_device_t *device) {
    text_t name = TEXT_INITIALIZER(device->device.name);
    device_name(device, &name);
    device->device.parent = device->parent ? &device->parent->device : root_hub(device->controller);
    device->device.bus = &usb_bus_type;
    device->device.type_name = usb_device_type;
    device->device.attributes = usb_device_attributes;
    device_add(&device->device);
    for (int index = 0; index < device->interface_count; index++) {
        usb_interface_t *interface = &device->interfaces[index];
        text_t interface_name = TEXT_INITIALIZER(interface->device.name);
        text_append(&interface_name, device->device.name);
        text_append(&interface_name, ":");
        text_append_decimal(&interface_name, device->configuration_value);
        text_append(&interface_name, ".");
        text_append_decimal(&interface_name, interface->descriptor.interface_number);
        interface->usb_device = device;
        interface->device.parent = &device->device;
        interface->device.bus = &usb_bus_type;
        interface->device.type_name = usb_interface_type;
        interface->device.attributes = usb_interface_attributes;
        device_add(&interface->device);
    }
}

/* Interfaces go first (their drivers disconnect), then the device; the caller frees it. */
void usb_bus_device_remove(usb_device_t *device) {
    device_remove(&device->device);
}

int usb_bus_device_reset_resume(usb_device_t *device) {
    for (int index = 0; index < device->interface_count; index++) {
        const device_t *interface = &device->interfaces[index].device;
        if (interface->driver && !((const usb_class_driver_t *)interface->match)->reset_resume) return -1;
    }
    for (int index = 0; index < device->interface_count; index++) {
        usb_interface_t *interface = &device->interfaces[index];
        const usb_class_driver_t *class_driver = interface->device.match;
        if (interface->device.driver && class_driver->reset_resume(interface->device.driver_data, interface) != 0) return -1;
    }
    return 0;
}

void usb_bus_poll_drivers(void) {
    for (unsigned index = 0; index < USB_BUS_DRIVER_COUNT; index++)
        if (usb_bus_drivers[index].class_driver->poll) usb_bus_drivers[index].class_driver->poll();
}

void usb_bus_initialize(void) {
    if (!bus_register(&usb_bus_type)) serial_puts("[USB] /sys/bus/usb not created\n");
    for (unsigned index = 0; index < USB_BUS_DRIVER_COUNT; index++) driver_register(&usb_bus_drivers[index].driver);
}
