/* kernel/drivers/usb/usb.h — USB core: enumeration, descriptors, class driver dispatch (see docs/drivers/usb.md). */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include "drivers/usb/host/xhci.h"
#include "device/device.h"
#include "lib/locks/sleep_lock.h"

#define USB_DESCRIPTOR_DEVICE          1
#define USB_DESCRIPTOR_CONFIGURATION   2
#define USB_DESCRIPTOR_INTERFACE       4
#define USB_DESCRIPTOR_STRING          3
#define USB_DESCRIPTOR_ENDPOINT        5
#define USB_DESCRIPTOR_HID             0x21
#define USB_DESCRIPTOR_HID_REPORT      0x22
#define USB_DESCRIPTOR_INTERFACE_ASSOCIATION 0x0B
#define USB_DESCRIPTOR_SUPERSPEED_ENDPOINT_COMPANION 0x30

#define USB_REQUEST_GET_STATUS         0
#define USB_REQUEST_CLEAR_FEATURE      1
#define USB_REQUEST_SET_FEATURE        3
#define USB_REQUEST_GET_DESCRIPTOR     6
#define USB_REQUEST_SET_CONFIGURATION  9
#define USB_REQUEST_SET_INTERFACE      11

/* bmRequestType: direction | type | recipient. */
#define USB_REQUEST_DIRECTION_IN       0x80
#define USB_REQUEST_TYPE_CLASS         0x20
#define USB_REQUEST_RECIPIENT_DEVICE   0x00
#define USB_REQUEST_RECIPIENT_INTERFACE 0x01
#define USB_REQUEST_RECIPIENT_OTHER    0x03

#define USB_ENDPOINT_DIRECTION_IN      0x80
#define USB_TRANSFER_TYPE_MASK         0x03
#define USB_TRANSFER_TYPE_ISOCHRONOUS  1
#define USB_TRANSFER_TYPE_BULK         2
#define USB_TRANSFER_TYPE_INTERRUPT    3

#define USB_MAXIMUM_INTERFACES         8
#define USB_MAXIMUM_INTERFACE_ENDPOINTS 4
#define USB_CONTROL_BUFFER_SIZE        4096
#define USB_COMPANION_SIZE             6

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

/* An endpoint with the bandwidth values of its SuperSpeed companion or high-speed high-bandwidth bits. */
typedef struct __attribute__((packed)) {
    usb_endpoint_descriptor_t descriptor;   /* first member: descriptor pointers handed to class drivers lead back here */
    uint8_t  max_burst;                     /* additional packets per burst (USB 3) or per microframe (USB 2) */
    uint8_t  mult;                          /* SuperSpeed isochronous: additional bursts per service interval */
    uint32_t bytes_per_interval;            /* data per service interval of a periodic endpoint */
} usb_endpoint_t;

/* The descriptors of one alternate setting: its interface descriptor up to the next interface. */
typedef struct {
    const uint8_t *start;
    uint16_t length;
    uint8_t  speed;                         /* of the device: high speed reads bandwidth from wMaxPacketSize */
} usb_descriptor_range_t;

typedef struct {
    usb_interface_descriptor_t descriptor;
    uint8_t endpoint_count;
    usb_endpoint_t endpoints[USB_MAXIMUM_INTERFACE_ENDPOINTS];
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
    sleep_lock_t control_lock;          /* endpoint 0 takes one request at a time; class drivers call from several threads */
    uint8_t  interface_count;
    uint8_t  configuration_value;
    uint8_t *configuration;             /* the whole configuration descriptor, for alternate settings and class descriptors */
    uint16_t configuration_length;
    usb_interface_t interfaces[USB_MAXIMUM_INTERFACES];
    device_t device;                    /* <bus>-<port>[.<port>...] on the usb bus */
} usb_device_t;

/* probe returns the driver's per-interface state, or NULL when it does not take the interface. */
typedef struct usb_class_driver {
    uint8_t interface_class;
    void *(*probe)(usb_device_t *device, const usb_interface_t *interface);
    void  (*disconnect)(void *driver_data);
    void  (*poll)(void);                /* deferred work outside transfer callbacks, may be NULL */
    /* After system sleep reset the device: reopen endpoints and restart transfers; 0 or -1. NULL re-enumerates the device. */
    int   (*reset_resume)(void *driver_data, const usb_interface_t *interface);
} usb_class_driver_t;

/* Starts the USB thread: controller start, enumeration, hotplug and class-driver deferred work, all interrupt driven. */
void usb_initialize(void);

/* Between usb.c and usb_bus.c: the usb bus, class drivers bound to interfaces through it (Linux drivers/usb/core). */
void usb_bus_initialize(void);
void usb_bus_device_add(usb_device_t *device);
void usb_bus_device_remove(usb_device_t *device);
void usb_bus_poll_drivers(void);
/* Calls reset_resume of every bound interface driver; -1 when one fails or has none. */
int  usb_bus_device_reset_resume(usb_device_t *device);

usb_device_t *usb_device_attach(xhci_controller_t *controller, usb_device_t *parent, uint8_t port, uint8_t speed);
void usb_device_detach(usb_device_t *device);
usb_device_t *usb_device_find_child(xhci_controller_t *controller, const usb_device_t *parent, uint8_t port);

/* Data goes through the shared device->control_buffer; returns transferred bytes or -1. */
int usb_control_transfer(usb_device_t *device, uint8_t request_type, uint8_t request,
                         uint16_t value, uint16_t index, uint16_t length);

/* A control request whose data stage uses the caller's DMA buffer: safe from any thread. */
typedef struct {
    uint8_t  request_type;
    uint8_t  request;
    uint16_t value;
    uint16_t index;
    uint16_t length;
} usb_control_request_t;

int usb_control_transfer_buffer(usb_device_t *device, const usb_control_request_t *request, uint64_t buffer_physical);
/* String descriptor index in US English as ASCII (other characters become '?'); 0 or -1 with an empty text. */
int usb_string_read(usb_device_t *device, uint8_t index, char *text, uint32_t capacity);
/* The endpoint must come from usb_interface_find_endpoint or be the descriptor of a usb_endpoint_t. */
int usb_endpoint_open(usb_device_t *device, const usb_endpoint_descriptor_t *endpoint);
const usb_endpoint_descriptor_t *usb_interface_find_endpoint(const usb_interface_t *interface,
                                                             uint8_t transfer_type, int direction_in);
/* ── usb_descriptors.c: descriptor walking, bounds-checked (device descriptors are untrusted input) ── */
static inline usb_descriptor_range_t usb_device_configuration(const usb_device_t *device) {
    return (usb_descriptor_range_t){ device->configuration, device->configuration_length, device->location.speed };
}
/* The descriptor at *offset inside range, advancing *offset; NULL at the end or at a malformed one. */
const uint8_t *usb_descriptor_next(const usb_descriptor_range_t *range, uint32_t *offset);
/* The next alternate setting from *offset on: its interface descriptor up to the next interface or association; 0 or -1. */
int usb_alternate_setting_next(const usb_descriptor_range_t *configuration, uint32_t *offset, usb_descriptor_range_t *range);
/* Alternate settings (alternate 0 is the one parsed into usb_interface_t): 0 on success, -1 when absent. */
int usb_alternate_setting_find(const usb_descriptor_range_t *configuration, uint8_t interface_number, uint8_t alternate,
                               usb_descriptor_range_t *range);
int usb_alternate_setting_endpoint(const usb_descriptor_range_t *range, uint8_t transfer_type, int direction_in,
                                   usb_endpoint_t *endpoint);
int  usb_endpoint_matches(const usb_endpoint_descriptor_t *endpoint, uint8_t transfer_type, int direction_in);
void usb_endpoint_parse(usb_endpoint_t *endpoint, const uint8_t *descriptor, uint8_t speed);
void usb_endpoint_companion_parse(usb_endpoint_t *endpoint, const uint8_t *descriptor);
int usb_interface_select_alternate(usb_device_t *device, uint8_t interface_number, uint8_t alternate);

static inline void usb_memory_copy(void *destination, const void *source, size_t length) {
    volatile uint8_t *to = destination;
    const uint8_t *from = source;
    while (length--) *to++ = *from++;
}
