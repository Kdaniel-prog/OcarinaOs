/* kernel/drivers/usb/usb.h — USB core: enumeration, descriptors, class driver dispatch (see docs/drivers/usb.md). */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include "xhci.h"
#include "device/device.h"

#define USB_DESCRIPTOR_DEVICE          1
#define USB_DESCRIPTOR_CONFIGURATION   2
#define USB_DESCRIPTOR_INTERFACE       4
#define USB_DESCRIPTOR_ENDPOINT        5
#define USB_DESCRIPTOR_HID             0x21
#define USB_DESCRIPTOR_HID_REPORT      0x22

#define USB_REQUEST_GET_STATUS         0
#define USB_REQUEST_CLEAR_FEATURE      1
#define USB_REQUEST_SET_FEATURE        3
#define USB_REQUEST_GET_DESCRIPTOR     6
#define USB_REQUEST_SET_CONFIGURATION  9

/* bmRequestType: direction | type | recipient. */
#define USB_REQUEST_DIRECTION_IN       0x80
#define USB_REQUEST_TYPE_CLASS         0x20
#define USB_REQUEST_RECIPIENT_DEVICE   0x00
#define USB_REQUEST_RECIPIENT_INTERFACE 0x01
#define USB_REQUEST_RECIPIENT_OTHER    0x03

#define USB_ENDPOINT_DIRECTION_IN      0x80
#define USB_TRANSFER_TYPE_MASK         0x03
#define USB_TRANSFER_TYPE_BULK         2
#define USB_TRANSFER_TYPE_INTERRUPT    3

#define USB_MAXIMUM_INTERFACES         8
#define USB_MAXIMUM_INTERFACE_ENDPOINTS 4
#define USB_CONTROL_BUFFER_SIZE        4096

typedef struct __attribute__((packed)) {
    uint8_t  length;
    uint8_t  descriptor_type;
    uint16_t usb_version;
    uint8_t  device_class;
    uint8_t  device_subclass;
    uint8_t  device_protocol;
    uint8_t  max_packet_size;
    uint16_t vendor_id;
    uint16_t product_id;
    uint16_t device_version;
    uint8_t  manufacturer_index;
    uint8_t  product_index;
    uint8_t  serial_number_index;
    uint8_t  configuration_count;
} usb_device_descriptor_t;

typedef struct __attribute__((packed)) {
    uint8_t  length;
    uint8_t  descriptor_type;
    uint16_t total_length;
    uint8_t  interface_count;
    uint8_t  configuration_value;
    uint8_t  configuration_index;
    uint8_t  attributes;
    uint8_t  max_power;
} usb_configuration_descriptor_t;

typedef struct __attribute__((packed)) {
    uint8_t length;
    uint8_t descriptor_type;
    uint8_t interface_number;
    uint8_t alternate_setting;
    uint8_t endpoint_count;
    uint8_t interface_class;
    uint8_t interface_subclass;
    uint8_t interface_protocol;
    uint8_t interface_index;
} usb_interface_descriptor_t;

typedef struct __attribute__((packed)) {
    uint8_t  length;
    uint8_t  descriptor_type;
    uint8_t  endpoint_address;
    uint8_t  attributes;
    uint16_t max_packet_size;
    uint8_t  interval;
} usb_endpoint_descriptor_t;

typedef struct {
    usb_interface_descriptor_t descriptor;
    uint8_t endpoint_count;
    usb_endpoint_descriptor_t endpoints[USB_MAXIMUM_INTERFACE_ENDPOINTS];
    uint16_t hid_report_descriptor_length;     /* from the HID class descriptor, 0 if none */
    device_t device;                           /* <bus>-<ports>:<configuration>.<interface> on the usb bus */
    struct usb_device *usb_device;
} usb_interface_t;

struct usb_class_driver;

typedef struct usb_device {
    xhci_controller_t *controller;
    struct usb_device *parent;          /* hub the device hangs off, NULL on a root port */
    uint8_t  port;                      /* port on the parent hub, or root port */
    uint8_t  depth;                     /* 0 on a root port */
    uint8_t  slot_id;
    uint8_t  multiple_transaction_translators;   /* set by the hub driver */
    xhci_device_location_t location;
    usb_device_descriptor_t descriptor;
    uint8_t *control_buffer;            /* USB_CONTROL_BUFFER_SIZE bytes of DMA memory for control transfers */
    uint64_t control_buffer_physical;
    uint8_t  interface_count;
    uint8_t  configuration_value;
    usb_interface_t interfaces[USB_MAXIMUM_INTERFACES];
    device_t device;                    /* <bus>-<port>[.<port>...] on the usb bus */
} usb_device_t;

/* probe returns the driver's per-interface state, or NULL when it does not take the interface. */
typedef struct usb_class_driver {
    uint8_t interface_class;
    void *(*probe)(usb_device_t *device, const usb_interface_t *interface);
    void  (*disconnect)(void *driver_data);
    void  (*poll)(void);                /* deferred work outside transfer callbacks, may be NULL */
} usb_class_driver_t;

/* Starts the USB thread: controller start, enumeration, hotplug and class-driver deferred work, all interrupt driven. */
void usb_initialize(void);

/* Between usb.c and usb_bus.c: the usb bus, class drivers bound to interfaces through it (Linux drivers/usb/core). */
void usb_bus_initialize(void);
void usb_bus_device_add(usb_device_t *device);
void usb_bus_device_remove(usb_device_t *device);
void usb_bus_poll_drivers(void);

usb_device_t *usb_device_attach(xhci_controller_t *controller, usb_device_t *parent, uint8_t port, uint8_t speed);
void usb_device_detach(usb_device_t *device);
usb_device_t *usb_device_find_child(xhci_controller_t *controller, const usb_device_t *parent, uint8_t port);

/* Data goes through device->control_buffer; returns transferred bytes or -1. */
int usb_control_transfer(usb_device_t *device, uint8_t request_type, uint8_t request,
                         uint16_t value, uint16_t index, uint16_t length);
int usb_endpoint_open(usb_device_t *device, const usb_endpoint_descriptor_t *endpoint);
const usb_endpoint_descriptor_t *usb_interface_find_endpoint(const usb_interface_t *interface,
                                                             uint8_t transfer_type, int direction_in);

static inline void usb_memory_copy(void *destination, const void *source, size_t length) {
    volatile uint8_t *to = destination;
    const uint8_t *from = source;
    while (length--) *to++ = *from++;
}
