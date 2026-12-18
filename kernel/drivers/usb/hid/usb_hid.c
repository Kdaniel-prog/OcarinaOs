/* kernel/drivers/usb/hid/usb_hid.c — USB HID: boot keyboards and mice on the PS/2 input path, everything else parsed onto its own evdev node (see docs/drivers/usb.md). */
#include "usb_hid.h"
#include "drivers/input/ps2/kbd.h"
#include "drivers/input/ps2/mouse.h"
#include "drivers/input/evdev/evdev.h"
#include "hid_report.h"
#include "hal/platform/serial.h"
#include "mm/heap/heap.h"

#define USB_CLASS_HID              3
#define HID_SUBCLASS_BOOT          1
#define HID_PROTOCOL_KEYBOARD      1
#define HID_PROTOCOL_MOUSE         2
#define HID_PROTOCOL_REPORT        0xFF   /* driver-internal: reports go through the parsed descriptor */
#define HID_REQUEST_SET_IDLE       0x0A
#define HID_REQUEST_SET_PROTOCOL   0x0B
#define HID_BOOT_PROTOCOL          0
#define HID_MAXIMUM_DEVICES        8
#define HID_NAME_LENGTH            24
#define HID_REPORT_BUFFER_SIZE     4096   /* one DMA page */
#define HID_RESTART_LIMIT          3

#define KEYBOARD_REPORT_SIZE       8
#define KEYBOARD_FIRST_KEY_SLOT    2
#define KEYBOARD_FIRST_KEY_USAGE   0x04
#define KEYBOARD_ROLLOVER_ERROR    0x01
#define MOUSE_REPORT_MINIMUM_SIZE  3

#define SCANCODE_EXTENDED_PREFIX   0xE0
#define SCANCODE_RELEASE_BIT       0x80
#define TABLE_EXTENDED             0x80   /* table flag: the key needs the 0xE0 prefix */

typedef struct {
    usb_device_t *device;
    uint8_t  protocol;
    uint8_t  endpoint_address;
    uint16_t report_length;
    uint8_t *report;
    uint64_t report_physical;
    uint8_t  previous_report[KEYBOARD_REPORT_SIZE];
    int      needs_restart;
    int      restart_count;
    hid_report_t   *parsed;             /* report protocol devices only */
    evdev_device_t *evdev;
} usb_hid_device_t;

static usb_hid_device_t *hid_devices[HID_MAXIMUM_DEVICES];

/* HID usage (keyboard page) to scancode set 1; TABLE_EXTENDED marks 0xE0 keys. */
static const uint8_t usage_to_scancode[] = {
    [0x04] = 0x1E, [0x05] = 0x30, [0x06] = 0x2E, [0x07] = 0x20, [0x08] = 0x12, [0x09] = 0x21, [0x0A] = 0x22,
    [0x0B] = 0x23, [0x0C] = 0x17, [0x0D] = 0x24, [0x0E] = 0x25, [0x0F] = 0x26, [0x10] = 0x32, [0x11] = 0x31,
    [0x12] = 0x18, [0x13] = 0x19, [0x14] = 0x10, [0x15] = 0x13, [0x16] = 0x1F, [0x17] = 0x14, [0x18] = 0x16,
    [0x19] = 0x2F, [0x1A] = 0x11, [0x1B] = 0x2D, [0x1C] = 0x15, [0x1D] = 0x2C,
    [0x1E] = 0x02, [0x1F] = 0x03, [0x20] = 0x04, [0x21] = 0x05, [0x22] = 0x06, [0x23] = 0x07, [0x24] = 0x08,
    [0x25] = 0x09, [0x26] = 0x0A, [0x27] = 0x0B,
    [0x28] = 0x1C, [0x29] = 0x01, [0x2A] = 0x0E, [0x2B] = 0x0F, [0x2C] = 0x39, [0x2D] = 0x0C, [0x2E] = 0x0D,
    [0x2F] = 0x1A, [0x30] = 0x1B, [0x31] = 0x2B, [0x32] = 0x2B, [0x33] = 0x27, [0x34] = 0x28, [0x35] = 0x29,
    [0x36] = 0x33, [0x37] = 0x34, [0x38] = 0x35, [0x39] = 0x3A,
    [0x3A] = 0x3B, [0x3B] = 0x3C, [0x3C] = 0x3D, [0x3D] = 0x3E, [0x3E] = 0x3F, [0x3F] = 0x40, [0x40] = 0x41,
    [0x41] = 0x42, [0x42] = 0x43, [0x43] = 0x44, [0x44] = 0x57, [0x45] = 0x58,
    [0x46] = TABLE_EXTENDED | 0x37, [0x47] = 0x46,
    [0x49] = TABLE_EXTENDED | 0x52, [0x4A] = TABLE_EXTENDED | 0x47, [0x4B] = TABLE_EXTENDED | 0x49,
    [0x4C] = TABLE_EXTENDED | 0x53, [0x4D] = TABLE_EXTENDED | 0x4F, [0x4E] = TABLE_EXTENDED | 0x51,
    [0x4F] = TABLE_EXTENDED | 0x4D, [0x50] = TABLE_EXTENDED | 0x4B, [0x51] = TABLE_EXTENDED | 0x50,
    [0x52] = TABLE_EXTENDED | 0x48,
    [0x53] = 0x45, [0x54] = TABLE_EXTENDED | 0x35, [0x55] = 0x37, [0x56] = 0x4A, [0x57] = 0x4E,
    [0x58] = TABLE_EXTENDED | 0x1C, [0x59] = 0x4F, [0x5A] = 0x50, [0x5B] = 0x51, [0x5C] = 0x4B, [0x5D] = 0x4C,
    [0x5E] = 0x4D, [0x5F] = 0x47, [0x60] = 0x48, [0x61] = 0x49, [0x62] = 0x52, [0x63] = 0x53, [0x64] = 0x56,
    [0x65] = TABLE_EXTENDED | 0x5D,
};

/* Modifier byte bits 0–7: left Ctrl, Shift, Alt, GUI, then right Ctrl, Shift, Alt, GUI. */
static const uint8_t modifier_to_scancode[8] = {
    0x1D, 0x2A, 0x38, TABLE_EXTENDED | 0x5B, TABLE_EXTENDED | 0x1D, 0x36, TABLE_EXTENDED | 0x38, TABLE_EXTENDED | 0x5C,
};

/* keyboard_process_scancode and mouse_process_motion lock against the PS/2 interrupt handlers themselves. */
static void key_event(uint8_t table_entry, int pressed) {
    if (!table_entry) return;
    if (table_entry & TABLE_EXTENDED) keyboard_process_scancode(SCANCODE_EXTENDED_PREFIX);
    keyboard_process_scancode((uint8_t)((table_entry & ~TABLE_EXTENDED) | (pressed ? 0 : SCANCODE_RELEASE_BIT)));
}

static uint8_t usage_lookup(uint8_t usage) {
    return usage < sizeof(usage_to_scancode) ? usage_to_scancode[usage] : 0;
}

static int report_contains_key(const uint8_t *report, uint8_t usage) {
    for (int slot = KEYBOARD_FIRST_KEY_SLOT; slot < KEYBOARD_REPORT_SIZE; slot++)
        if (report[slot] == usage) return 1;
    return 0;
}

/* Boot reports list the keys held now; presses and releases are the differences to the previous report. */
static void keyboard_report_process(usb_hid_device_t *hid, const uint8_t *report) {
    uint8_t *previous = hid->previous_report;
    if (report[KEYBOARD_FIRST_KEY_SLOT] == KEYBOARD_ROLLOVER_ERROR) return;
    uint8_t changed_modifiers = report[0] ^ previous[0];
    for (int bit = 0; bit < 8; bit++)
        if (changed_modifiers & (1u << bit)) key_event(modifier_to_scancode[bit], (report[0] >> bit) & 1);
    for (int slot = KEYBOARD_FIRST_KEY_SLOT; slot < KEYBOARD_REPORT_SIZE; slot++)
        if (previous[slot] >= KEYBOARD_FIRST_KEY_USAGE && !report_contains_key(report, previous[slot]))
            key_event(usage_lookup(previous[slot]), 0);
    for (int slot = KEYBOARD_FIRST_KEY_SLOT; slot < KEYBOARD_REPORT_SIZE; slot++)
        if (report[slot] >= KEYBOARD_FIRST_KEY_USAGE && !report_contains_key(previous, report[slot]))
            key_event(usage_lookup(report[slot]), 1);
    usb_memory_copy(previous, report, KEYBOARD_REPORT_SIZE);
}

static void mouse_report_process(const uint8_t *report) {
    mouse_process_motion((int8_t)report[1], (int8_t)report[2], report[0]);
}

static void evdev_sink(void *context, uint16_t type, uint16_t code, int32_t value) {
    evdev_emit(context, type, code, value);
}

static void capability_sink(void *context, uint16_t type, uint16_t code, int32_t minimum, int32_t maximum, int32_t fuzz, int32_t flat) {
    if (type == EV_ABS) evdev_set_axis(context, code, minimum, maximum, fuzz, flat);
    else evdev_set_capability(context, type, code);
}

static void report_received(void *context, uint8_t completion_code, uint32_t length);

static int report_submit(usb_hid_device_t *hid) {
    return xhci_transfer_submit(hid->device->controller, hid->device->slot_id, hid->endpoint_address,
                                hid->report_physical, hid->report_length, report_received, hid);
}

static void report_received(void *context, uint8_t completion_code, uint32_t length) {
    usb_hid_device_t *hid = context;
    if (completion_code != XHCI_COMPLETION_SUCCESS && completion_code != XHCI_COMPLETION_SHORT_PACKET) {
        hid->needs_restart = 1;
        return;
    }
    hid->restart_count = 0;   /* the limit counts consecutive failures, not failures over the device's lifetime */
    if (hid->protocol == HID_PROTOCOL_KEYBOARD && length >= KEYBOARD_REPORT_SIZE) keyboard_report_process(hid, hid->report);
    if (hid->protocol == HID_PROTOCOL_MOUSE && length >= MOUSE_REPORT_MINIMUM_SIZE) mouse_report_process(hid->report);
    if (hid->protocol == HID_PROTOCOL_REPORT) hid_report_decode(hid->parsed, hid->report, length, evdev_sink, hid->evdev);
    if (report_submit(hid) != 0) hid->needs_restart = 1;
}

/* The xHCI lock (recursive) orders this against report_received, which writes the restart fields under it. */
static void hid_poll(void) {
    xhci_lock_acquire();
    for (int index = 0; index < HID_MAXIMUM_DEVICES; index++) {
        usb_hid_device_t *hid = hid_devices[index];
        if (!hid || !hid->needs_restart || hid->restart_count >= HID_RESTART_LIMIT) continue;
        hid->needs_restart = 0;
        if (++hid->restart_count == HID_RESTART_LIMIT) serial_puts("[USB] HID device keeps failing, giving up\n");
        if (xhci_endpoint_recover(hid->device->controller, hid->device->slot_id, hid->endpoint_address) == 0)
            report_submit(hid);
    }
    xhci_lock_release();
}

static void hid_disconnect(void *driver_data) {
    usb_hid_device_t *hid = driver_data;
    for (int index = 0; index < HID_MAXIMUM_DEVICES; index++)
        if (hid_devices[index] == hid) hid_devices[index] = NULL;
    if (hid->evdev) evdev_unregister(hid->evdev);
    if (hid->parsed) kfree(hid->parsed);
    if (hid->report) dma_free(hid->report_physical, 1);
    kfree(hid);
}

static void name_append_hex(char *name, int *position, uint16_t value) {
    static const char digits[] = "0123456789abcdef";
    for (int shift = 12; shift >= 0; shift -= 4) name[(*position)++] = digits[(value >> shift) & 0xF];
}

/* Fetches and parses the report descriptor, then builds the evdev node; 0 when the device maps to evdev. */
static int report_protocol_setup(usb_hid_device_t *hid, const usb_interface_t *interface) {
    usb_device_t *device = hid->device;
    uint16_t length = interface->hid_report_descriptor_length;
    if (!length || length > USB_CONTROL_BUFFER_SIZE) return -1;
    int received = usb_control_transfer(device, USB_REQUEST_DIRECTION_IN | USB_REQUEST_RECIPIENT_INTERFACE, USB_REQUEST_GET_DESCRIPTOR,
                                        USB_DESCRIPTOR_HID_REPORT << 8, interface->descriptor.interface_number, length);
    if (received <= 0) return -1;
    hid->parsed = kmalloc(sizeof(hid_report_t));
    if (!hid->parsed) return -1;
    char name[HID_NAME_LENGTH] = "USB HID ";
    int position = 8;
    name_append_hex(name, &position, device->descriptor.vendor_id);
    name[position++] = ':';
    name_append_hex(name, &position, device->descriptor.product_id);
    hid->evdev = evdev_create(name, BUS_USB, device->descriptor.vendor_id, device->descriptor.product_id);
    if (!hid->evdev) return -1;
    int mapped = hid_report_parse(hid->parsed, device->control_buffer, (uint32_t)received, capability_sink, hid->evdev);
    if (mapped <= 0 || hid->parsed->input_report_bytes > HID_REPORT_BUFFER_SIZE) return -1;
    if (hid->parsed->input_report_bytes > hid->report_length) hid->report_length = (uint16_t)hid->parsed->input_report_bytes;
    return 0;
}

/* A reset device starts in report protocol, so the boot protocol is asked for again after sleep. */
static void requests_send(usb_hid_device_t *hid, uint8_t interface_number) {
    uint8_t request_type = USB_REQUEST_TYPE_CLASS | USB_REQUEST_RECIPIENT_INTERFACE;
    if (hid->protocol != HID_PROTOCOL_REPORT)
        usb_control_transfer(hid->device, request_type, HID_REQUEST_SET_PROTOCOL, HID_BOOT_PROTOCOL, interface_number, 0);
    usb_control_transfer(hid->device, request_type, HID_REQUEST_SET_IDLE, 0, interface_number, 0);   /* optional, may stall */
}

static int hid_reset_resume(void *driver_data, const usb_interface_t *interface) {
    usb_hid_device_t *hid = driver_data;
    requests_send(hid, interface->descriptor.interface_number);
    hid->needs_restart = 0;
    hid->restart_count = 0;
    const usb_endpoint_descriptor_t *endpoint = usb_interface_find_endpoint(interface, USB_TRANSFER_TYPE_INTERRUPT, 1);
    return usb_endpoint_open(hid->device, endpoint) == 0 && report_submit(hid) == 0 ? 0 : -1;
}

static void *hid_probe(usb_device_t *device, const usb_interface_t *interface) {
    const usb_interface_descriptor_t *descriptor = &interface->descriptor;
    int boot = descriptor->interface_subclass == HID_SUBCLASS_BOOT &&
               (descriptor->interface_protocol == HID_PROTOCOL_KEYBOARD || descriptor->interface_protocol == HID_PROTOCOL_MOUSE);
    const usb_endpoint_descriptor_t *endpoint = usb_interface_find_endpoint(interface, USB_TRANSFER_TYPE_INTERRUPT, 1);
    int free_index = 0;
    while (free_index < HID_MAXIMUM_DEVICES && hid_devices[free_index]) free_index++;
    if (!endpoint || free_index == HID_MAXIMUM_DEVICES) return NULL;

    usb_hid_device_t *hid = kmalloc(sizeof(usb_hid_device_t));
    if (!hid) return NULL;
    uint8_t *bytes = (uint8_t *)hid;
    for (size_t offset = 0; offset < sizeof(*hid); offset++) bytes[offset] = 0;
    hid->device = device;
    hid->protocol = boot ? descriptor->interface_protocol : HID_PROTOCOL_REPORT;
    hid->endpoint_address = endpoint->endpoint_address;
    hid->report_length = endpoint->max_packet_size & 0x7FF;
    hid->report = xhci_dma_allocate(device->controller, 1, &hid->report_physical);
    if (!hid->report) { kfree(hid); return NULL; }

    if (!boot && report_protocol_setup(hid, interface) != 0) {
        hid_disconnect(hid);
        return NULL;
    }
    requests_send(hid, descriptor->interface_number);
    if (usb_endpoint_open(device, endpoint) != 0) {
        hid_disconnect(hid);
        return NULL;
    }
    if (!boot && evdev_register(hid->evdev) != 0) {
        hid->evdev = NULL;   /* evdev_register freed it */
        hid_disconnect(hid);
        return NULL;
    }
    if (report_submit(hid) != 0) {
        hid_disconnect(hid);
        return NULL;
    }
    hid_devices[free_index] = hid;
    if (boot) serial_puts(hid->protocol == HID_PROTOCOL_KEYBOARD ? "[USB] HID keyboard ready\n" : "[USB] HID mouse ready\n");
    return hid;
}

const usb_class_driver_t usb_hid_driver = {
    .interface_class = USB_CLASS_HID,
    .probe = hid_probe,
    .disconnect = hid_disconnect,
    .poll = hid_poll,
    .reset_resume = hid_reset_resume,
};
