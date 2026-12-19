/* kernel/drivers/usb/usb_descriptors.c — USB descriptor walking shared by the core and the class drivers; untrusted input, fuzzed (see docs/drivers/usb.md). */
#include "usb.h"

#define USB_PACKET_SIZE_MASK            0x7FF
#define USB_HIGH_BANDWIDTH_SHIFT        11      /* wMaxPacketSize bits 12:11: extra transactions per microframe */
#define USB_HIGH_BANDWIDTH_MASK         0x3
#define USB_COMPANION_MULT_MASK         0x3
#define USB_DESCRIPTOR_HEADER_SIZE      2

int usb_endpoint_matches(const usb_endpoint_descriptor_t *endpoint, uint8_t transfer_type, int direction_in) {
    int is_in = (endpoint->endpoint_address & USB_ENDPOINT_DIRECTION_IN) != 0;
    return (endpoint->attributes & USB_TRANSFER_TYPE_MASK) == transfer_type && is_in == !!direction_in;
}

static int endpoint_periodic(const usb_endpoint_t *endpoint) {
    uint8_t transfer_type = endpoint->descriptor.attributes & USB_TRANSFER_TYPE_MASK;
    return transfer_type == USB_TRANSFER_TYPE_ISOCHRONOUS || transfer_type == USB_TRANSFER_TYPE_INTERRUPT;
}

/* USB 2.0 section 9.6.6: a high-speed periodic endpoint may move up to 3 packets per microframe. */
void usb_endpoint_parse(usb_endpoint_t *endpoint, const uint8_t *descriptor, uint8_t speed) {
    usb_memory_copy(&endpoint->descriptor, descriptor, sizeof(usb_endpoint_descriptor_t));
    uint16_t packet = endpoint->descriptor.max_packet_size;
    int high_bandwidth = speed == XHCI_SPEED_HIGH && endpoint_periodic(endpoint);
    endpoint->max_burst = high_bandwidth ? (uint8_t)((packet >> USB_HIGH_BANDWIDTH_SHIFT) & USB_HIGH_BANDWIDTH_MASK) : 0;
    endpoint->mult = 0;
    endpoint->bytes_per_interval = (uint32_t)(packet & USB_PACKET_SIZE_MASK) * (endpoint->max_burst + 1u);
}

/* USB 3.2 section 9.6.7: bMaxBurst, bmAttributes (Mult for isochronous) and wBytesPerInterval. */
void usb_endpoint_companion_parse(usb_endpoint_t *endpoint, const uint8_t *descriptor) {
    endpoint->max_burst = descriptor[2];
    if ((endpoint->descriptor.attributes & USB_TRANSFER_TYPE_MASK) == USB_TRANSFER_TYPE_ISOCHRONOUS)
        endpoint->mult = descriptor[3] & USB_COMPANION_MULT_MASK;
    if (endpoint_periodic(endpoint)) endpoint->bytes_per_interval = (uint32_t)(descriptor[4] | descriptor[5] << 8);
}

const uint8_t *usb_descriptor_next(const usb_descriptor_range_t *range, uint32_t *offset) {
    if (*offset + USB_DESCRIPTOR_HEADER_SIZE > range->length) return NULL;
    const uint8_t *descriptor = range->start + *offset;
    if (descriptor[0] < USB_DESCRIPTOR_HEADER_SIZE || *offset + descriptor[0] > range->length) return NULL;
    *offset += descriptor[0];
    return descriptor;
}

static int interface_descriptor(const uint8_t *descriptor) {
    return descriptor[1] == USB_DESCRIPTOR_INTERFACE && descriptor[0] >= sizeof(usb_interface_descriptor_t);
}

int usb_alternate_setting_next(const usb_descriptor_range_t *configuration, uint32_t *offset, usb_descriptor_range_t *range) {
    const uint8_t *descriptor;
    while ((descriptor = usb_descriptor_next(configuration, offset)) && !interface_descriptor(descriptor)) {}
    if (!descriptor) return -1;
    *range = (usb_descriptor_range_t){ descriptor, descriptor[0], configuration->speed };
    uint32_t scan = *offset;
    const uint8_t *next;
    while ((next = usb_descriptor_next(configuration, &scan)) && !interface_descriptor(next)
           && next[1] != USB_DESCRIPTOR_INTERFACE_ASSOCIATION)
        range->length = (uint16_t)(scan - (uint32_t)(descriptor - configuration->start));
    return 0;
}

int usb_alternate_setting_find(const usb_descriptor_range_t *configuration, uint8_t interface_number, uint8_t alternate,
                               usb_descriptor_range_t *range) {
    uint32_t offset = 0;
    while (usb_alternate_setting_next(configuration, &offset, range) == 0) {
        const usb_interface_descriptor_t *interface = (const usb_interface_descriptor_t *)range->start;
        if (interface->interface_number == interface_number && interface->alternate_setting == alternate) return 0;
    }
    return -1;
}

int usb_alternate_setting_endpoint(const usb_descriptor_range_t *range, uint8_t transfer_type, int direction_in,
                                   usb_endpoint_t *endpoint) {
    uint32_t offset = range->start[0];
    const uint8_t *descriptor;
    while ((descriptor = usb_descriptor_next(range, &offset))) {
        if (descriptor[1] != USB_DESCRIPTOR_ENDPOINT || descriptor[0] < sizeof(usb_endpoint_descriptor_t)
            || !usb_endpoint_matches((const usb_endpoint_descriptor_t *)descriptor, transfer_type, direction_in)) continue;
        usb_endpoint_parse(endpoint, descriptor, range->speed);
        const uint8_t *companion = usb_descriptor_next(range, &offset);   /* a SuperSpeed companion directly follows its endpoint */
        if (companion && companion[1] == USB_DESCRIPTOR_SUPERSPEED_ENDPOINT_COMPANION && companion[0] >= USB_COMPANION_SIZE)
            usb_endpoint_companion_parse(endpoint, companion);
        return 0;
    }
    return -1;
}
