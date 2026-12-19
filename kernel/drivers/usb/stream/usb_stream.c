/* kernel/drivers/usb/stream/usb_stream.c — isochronous streams on xHCI: packet ring, in-order completion, bounded stop (see docs/drivers/usb.md). */
#include "usb_stream.h"
#include "hal/platform/serial.h"
#include "mm/heap/heap.h"

#define STREAM_PAGE_SIZE           4096u
#define STREAM_BOUNDARY            65536u   /* an xHCI TRB buffer must not cross a 64 KiB boundary */
#define STREAM_RING_ENTRIES        256u     /* every xHCI ring is one page of 16-byte TRBs */
#define STREAM_TRB_SHIFT           4

typedef enum { STREAM_IDLE, STREAM_RUNNING, STREAM_STOPPING, STREAM_GONE, STREAM_BROKEN, STREAM_STUCK } stream_state_t;

typedef struct {
    uint64_t trb_physical;
    uint32_t length;
} stream_packet_t;

struct usb_stream {
    usb_device_t *device;
    xhci_endpoint_reference_t endpoint;
    usb_stream_configuration_t configuration;
    uint8_t  interface_number;
    uint8_t  direction_in;
    stream_state_t state;
    uint32_t packet_capacity;               /* bytes per service interval */
    uint32_t packet_stride;                 /* a power of two, so no packet crosses a page or 64 KiB boundary */
    dma_buffer_t allocation;
    uint64_t allocation_pages;
    uint8_t *packets;
    uint64_t packets_physical;
    uint16_t head;                          /* oldest queued packet */
    uint16_t queued;
    uint64_t head_sequence;
    uint8_t  ring_owner[STREAM_RING_ENTRIES];   /* TRB index in its ring page -> packet index + 1, 0 when none */
    stream_packet_t slots[];
};

static uint32_t ring_entry(uint64_t trb_physical) {
    return (uint32_t)(trb_physical >> STREAM_TRB_SHIFT) & (STREAM_RING_ENTRIES - 1);
}

static uint8_t *packet_data(const usb_stream_t *stream, uint16_t index) {
    return stream->packets + (uint64_t)index * stream->packet_stride;
}

static usb_stream_status_t packet_status(uint8_t completion_code) {
    switch (completion_code) {
    case XHCI_COMPLETION_SUCCESS:        return USB_STREAM_PACKET_COMPLETE;
    case XHCI_COMPLETION_SHORT_PACKET:   return USB_STREAM_PACKET_SHORT;
    case XHCI_COMPLETION_MISSED_SERVICE: return USB_STREAM_PACKET_MISSED;
    case XHCI_COMPLETION_STOPPED:
    case XHCI_COMPLETION_STOPPED_LENGTH_INVALID:
    case XHCI_COMPLETION_STOPPED_SHORT_PACKET: return USB_STREAM_PACKET_CANCELLED;
    default:                             return USB_STREAM_PACKET_ERROR;
    }
}

/* The callback sees the packet still queued, so a usb_stream_start from it cannot hand the slot to the controller early. */
static void head_complete(usb_stream_t *stream, usb_stream_status_t status, uint32_t length) {
    uint16_t index = stream->head;
    usb_stream_packet_t packet = { packet_data(stream, index), length, status, stream->head_sequence };
    stream->configuration.complete(stream->configuration.context, &packet);
    stream->ring_owner[ring_entry(stream->slots[index].trb_physical)] = 0;
    stream->head = (uint16_t)((index + 1) % stream->configuration.packet_count);
    stream->queued--;
    stream->head_sequence++;
}

static void cancel_all(usb_stream_t *stream) {
    while (stream->queued) head_complete(stream, USB_STREAM_PACKET_CANCELLED, 0);
}

static void report_ring_empty(usb_stream_t *stream) {
    usb_stream_packet_t packet = { NULL, 0, USB_STREAM_RING_EMPTY, stream->head_sequence + stream->queued };
    stream->configuration.complete(stream->configuration.context, &packet);
}

static uint32_t completed_length(const usb_stream_t *stream, uint16_t index, usb_stream_status_t status, uint32_t residual) {
    if (status != USB_STREAM_PACKET_COMPLETE && status != USB_STREAM_PACKET_SHORT) return 0;
    uint32_t queued = stream->slots[index].length;
    return residual < queued ? queued - residual : 0;
}

/* One packet per service interval: an OUT packet takes what fill provides, an IN packet the whole slot. */
static void refill(usb_stream_t *stream) {
    uint16_t count = stream->configuration.packet_count;
    while (stream->state == STREAM_RUNNING && stream->queued < count) {
        uint16_t index = (uint16_t)((stream->head + stream->queued) % count);
        uint32_t length = stream->packet_capacity;
        if (!stream->direction_in) {
            int filled = stream->configuration.fill(stream->configuration.context, packet_data(stream, index), length);
            if (filled < 0) return;
            if ((uint32_t)filled < length) length = (uint32_t)filled;
        }
        uint64_t sequence = stream->head_sequence + stream->queued;
        int interrupt = (sequence + 1) % stream->configuration.interrupt_interval == 0 || stream->queued + 1 == count;
        uint64_t trb_physical = xhci_isochronous_queue(&stream->endpoint, stream->packets_physical + (uint64_t)index * stream->packet_stride,
                                                       length, interrupt);
        if (!trb_physical) return;
        stream->slots[index].trb_physical = trb_physical;
        stream->slots[index].length = length;
        stream->ring_owner[ring_entry(trb_physical)] = (uint8_t)(index + 1);
        stream->queued++;
    }
}

static void stream_gone(usb_stream_t *stream, stream_state_t state) {
    stream->state = state;
    cancel_all(stream);
}

/* Linux handle_isoc_transfer: TDs before the reported one got no event, so the controller skipped their intervals. */
static void stream_event(void *context, uint64_t trb_physical, uint8_t completion_code, uint32_t residual) {
    usb_stream_t *stream = context;
    if (completion_code == XHCI_COMPLETION_DEVICE_GONE) { stream_gone(stream, STREAM_GONE); return; }
    if (completion_code == XHCI_COMPLETION_DEVICE_STUCK) { stream_gone(stream, STREAM_STUCK); return; }
    if (completion_code == XHCI_COMPLETION_RING_UNDERRUN || completion_code == XHCI_COMPLETION_RING_OVERRUN) {
        report_ring_empty(stream);
        return;
    }
    uint8_t owner = trb_physical ? stream->ring_owner[ring_entry(trb_physical)] : 0;
    if (!owner || stream->slots[owner - 1].trb_physical != trb_physical) return;   /* a missed-service event without a TD, or stale */
    uint16_t target = (uint16_t)(owner - 1);
    while (stream->head != target) head_complete(stream, USB_STREAM_PACKET_MISSED, 0);
    usb_stream_status_t status = packet_status(completion_code);
    head_complete(stream, status, completed_length(stream, target, status, residual));
    refill(stream);
}

static int buffer_allocate(usb_stream_t *stream) {
    uint32_t stride = 1;
    while (stride < stream->packet_capacity) stride <<= 1;
    uint64_t alignment = stride < STREAM_PAGE_SIZE ? STREAM_PAGE_SIZE : (stride < STREAM_BOUNDARY ? stride : STREAM_BOUNDARY);
    uint64_t bytes = (uint64_t)stride * stream->configuration.packet_count;
    stream->allocation_pages = (bytes + alignment - 1) / STREAM_PAGE_SIZE + alignment / STREAM_PAGE_SIZE - 1;
    stream->allocation.virtual_address = xhci_dma_allocate(stream->endpoint.controller, stream->allocation_pages,
                                                           &stream->allocation.physical_address);
    if (!stream->allocation.virtual_address) return -1;
    stream->packet_stride = stride;
    stream->packets_physical = (stream->allocation.physical_address + alignment - 1) & ~(alignment - 1);
    stream->packets = (uint8_t *)stream->allocation.virtual_address + (stream->packets_physical - stream->allocation.physical_address);
    return 0;
}

static int configuration_valid(const usb_stream_endpoint_t *endpoint, const usb_stream_configuration_t *configuration) {
    const usb_endpoint_descriptor_t *descriptor = &endpoint->endpoint.descriptor;
    int direction_in = (descriptor->endpoint_address & USB_ENDPOINT_DIRECTION_IN) != 0;
    return (descriptor->attributes & USB_TRANSFER_TYPE_MASK) == USB_TRANSFER_TYPE_ISOCHRONOUS
        && endpoint->endpoint.bytes_per_interval && endpoint->endpoint.bytes_per_interval <= STREAM_BOUNDARY
        && configuration->packet_count >= 2 && configuration->packet_count <= USB_STREAM_MAXIMUM_PACKETS
        && configuration->interrupt_interval && configuration->complete && (direction_in || configuration->fill);
}

static void stream_free(usb_stream_t *stream) {
    if (stream->state == STREAM_STUCK) serial_puts("[USB] stream did not stop, keeping its DMA buffer\n");
    else if (stream->allocation.virtual_address) dma_free(stream->allocation.physical_address, stream->allocation_pages);
    kfree(stream);
}

usb_stream_t *usb_stream_open(usb_device_t *device, const usb_stream_endpoint_t *endpoint,
                              const usb_stream_configuration_t *configuration) {
    if (!configuration_valid(endpoint, configuration)) return NULL;
    usb_stream_t *stream = kmalloc(sizeof(usb_stream_t) + configuration->packet_count * sizeof(stream_packet_t));
    if (!stream) return NULL;
    uint8_t *bytes = (uint8_t *)stream;
    for (size_t offset = 0; offset < sizeof(usb_stream_t); offset++) bytes[offset] = 0;
    stream->device = device;
    stream->endpoint = (xhci_endpoint_reference_t){ device->controller, device->slot_id, endpoint->endpoint.descriptor.endpoint_address };
    stream->configuration = *configuration;
    stream->interface_number = endpoint->interface_number;
    stream->direction_in = (endpoint->endpoint.descriptor.endpoint_address & USB_ENDPOINT_DIRECTION_IN) != 0;
    stream->packet_capacity = endpoint->endpoint.bytes_per_interval;
    stream->state = STREAM_BROKEN;   /* nothing configured yet: close frees without commands */
    if (buffer_allocate(stream) != 0 || usb_endpoint_open(device, &endpoint->endpoint.descriptor) != 0) {
        stream_free(stream);
        return NULL;
    }
    stream->state = STREAM_IDLE;
    if (xhci_isochronous_attach(&stream->endpoint, stream_event, stream) != 0
        || usb_interface_select_alternate(device, endpoint->interface_number, endpoint->alternate_setting) != 0) {
        usb_stream_close(stream);
        return NULL;
    }
    return stream;
}

int usb_stream_start(usb_stream_t *stream) {
    xhci_lock_acquire();
    if (stream->state == STREAM_IDLE) stream->state = STREAM_RUNNING;
    int running = stream->state == STREAM_RUNNING;
    if (running) refill(stream);
    xhci_lock_release();
    return running ? 0 : -1;
}

static int stream_stop(usb_stream_t *stream) {
    if (stream->state != STREAM_RUNNING) return stream->state == STREAM_IDLE ? 0 : -1;
    stream->state = STREAM_STOPPING;   /* events during the commands still complete packets, but nothing is queued */
    int result = xhci_endpoint_stop(&stream->endpoint);
    if (stream->state != STREAM_STOPPING) return -1;   /* the unplug ended the stream meanwhile */
    cancel_all(stream);
    if (result == XHCI_TRANSFER_STUCK) {
        stream->state = STREAM_STUCK;
        return -1;
    }
    stream->state = result == 0 ? STREAM_IDLE : STREAM_BROKEN;
    return result;
}

int usb_stream_stop(usb_stream_t *stream) {
    xhci_lock_acquire();
    int result = stream_stop(stream);
    xhci_lock_release();
    return result;
}

/* The drop detaches the event handler under the xHCI lock, so no callback runs once the stream is freed. */
void usb_stream_close(usb_stream_t *stream) {
    xhci_lock_acquire();
    stream_stop(stream);
    int configured = stream->state == STREAM_IDLE || stream->state == STREAM_BROKEN;
    if (configured && xhci_endpoint_drop(&stream->endpoint) != 0) serial_puts("[USB] stream endpoint not dropped\n");
    xhci_lock_release();
    if (configured) usb_interface_select_alternate(stream->device, stream->interface_number, 0);
    stream_free(stream);
}
