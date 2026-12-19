/* kernel/drivers/camera/uvc/uvc_stream.c — UVC streaming: isochronous or bulk transfers and payload decoding like Linux uvc_video.c (see docs/drivers/camera.md). */
#include "uvc.h"
#include "mm/physical/dma.h"
#include "hal/platform/serial.h"

#define HEADER_FRAME_IDENTIFIER       0x01
#define HEADER_END_OF_FRAME           0x02
#define HEADER_ERROR                  0x40
#define HEADER_MINIMUM_LENGTH         2
#define ISOCHRONOUS_PACKETS           128   /* 16 ms of high-speed microframes, like Linux's 5 URBs of 32 packets */
#define ISOCHRONOUS_INTERRUPT_PACKETS 32
#define BULK_TRANSFER_BYTES           16384u
#define BULK_TRANSFER_PAGES           4
#define TRB_BOUNDARY                  0x10000u

static uvc_camera_t *camera_of(video_device_t *video) { return (uvc_camera_t *)video; }

/* ── Payloads (Linux uvc_video_decode_start, _data and _end) ───────────── */

/* Uncompressed frames must fill their buffer exactly (Linux uvc_video_validate_buffer). */
static void frame_finish(uvc_camera_t *camera) {
    video_buffer_t *buffer = camera->buffer;
    if (!buffer) return;
    camera->buffer = NULL;
    if (camera->format->bits_per_pixel && buffer->bytes_used != camera->frame->maximum_frame_bytes) buffer->error = 1;
    video_queue_buffer_done(&camera->video.queue, buffer);
}

/* A toggled frame identifier begins a frame and ends the last one even without its end bit. */
static void payload_begin(uvc_camera_t *camera, uint8_t flags) {
    int identifier = flags & HEADER_FRAME_IDENTIFIER;
    if (identifier != camera->last_identifier) {
        frame_finish(camera);
        camera->last_identifier = identifier;
        camera->buffer = video_queue_frame_begin(&camera->video.queue);
    }
    if (camera->buffer && (flags & HEADER_ERROR)) camera->buffer->error = 1;
}

/* After the end bit the rest of the frame's payloads find no buffer, until the identifier toggles. */
static void payload_end(uvc_camera_t *camera, uint8_t flags) {
    if (flags & HEADER_END_OF_FRAME) frame_finish(camera);
}

static int header_valid(const uint8_t *data, uint32_t length) {
    return length >= HEADER_MINIMUM_LENGTH && data[0] >= HEADER_MINIMUM_LENGTH && data[0] <= length;
}

/* ── Isochronous: one payload per packet ───────────────────────────────── */

static void isochronous_complete(void *context, const usb_stream_packet_t *packet) {
    uvc_camera_t *camera = context;
    if (packet->status == USB_STREAM_RING_EMPTY) {
        if (camera->running) usb_stream_start(camera->stream);
        return;
    }
    if (packet->status == USB_STREAM_PACKET_ERROR && camera->buffer) camera->buffer->error = 1;
    if (packet->status != USB_STREAM_PACKET_COMPLETE && packet->status != USB_STREAM_PACKET_SHORT) return;
    if (!header_valid(packet->data, packet->length)) return;
    uint8_t header_length = packet->data[0], flags = packet->data[1];
    payload_begin(camera, flags);
    if (camera->buffer) video_buffer_append(camera->buffer, packet->data + header_length, packet->length - header_length);
    payload_end(camera, flags);
}

/* Linux uvc_video_start_transfer: the alternate setting with the least bandwidth that still carries one payload per interval. */
static const uvc_alternate_t *alternate_choose(const uvc_camera_t *camera) {
    uint32_t payload = uvc_payload_bytes(camera);
    const uvc_alternate_t *best = NULL;
    for (uint8_t index = 0; index < camera->description.alternate_count; index++) {
        const uvc_alternate_t *alternate = &camera->description.alternates[index];
        uint32_t bandwidth = alternate->endpoint.bytes_per_interval;
        if (bandwidth >= payload && (!best || bandwidth < best->endpoint.bytes_per_interval)) best = alternate;
    }
    return best;
}

static void isochronous_stop(uvc_camera_t *camera) {
    if (camera->stream) usb_stream_close(camera->stream);
    camera->stream = NULL;
}

static int isochronous_start(uvc_camera_t *camera) {
    const uvc_alternate_t *alternate = alternate_choose(camera);
    if (!alternate) return -EIO;
    usb_stream_endpoint_t endpoint = { camera->description.streaming_interface, alternate->alternate_setting, alternate->endpoint };
    usb_stream_configuration_t configuration = { NULL, isochronous_complete, camera, ISOCHRONOUS_PACKETS, ISOCHRONOUS_INTERRUPT_PACKETS };
    camera->stream = usb_stream_open(camera->usb, &endpoint, &configuration);
    if (!camera->stream) return -EIO;
    camera->running = 1;   /* no callback before usb_stream_start */
    if (usb_stream_start(camera->stream) == 0) return 0;
    isochronous_stop(camera);
    return -EIO;
}

/* ── Bulk: payloads span transfers (Linux uvc_video_decode_bulk) ───────── */

static void bulk_decode(uvc_camera_t *camera, uint32_t length) {
    uvc_bulk_t *bulk = &camera->bulk;
    const uint8_t *data = bulk->buffer;
    int short_transfer = length < bulk->transfer_bytes;
    if (length == 0 && !bulk->in_payload) return;
    bulk->payload_bytes += length;
    if (!bulk->in_payload) {
        bulk->in_payload = 1;
        bulk->skip_payload = !header_valid(data, length);
        if (!bulk->skip_payload) {
            uint8_t header_length = data[0];
            bulk->header_flags = data[1];
            payload_begin(camera, bulk->header_flags);
            data += header_length;
            length -= header_length;
        }
    }
    if (!bulk->skip_payload && camera->buffer) video_buffer_append(camera->buffer, data, length);
    if (!short_transfer && bulk->payload_bytes < bulk->payload_maximum) return;
    if (!bulk->skip_payload) payload_end(camera, bulk->header_flags);
    bulk->in_payload = 0;
    bulk->payload_bytes = 0;
}

static void bulk_complete(void *context, uint8_t completion_code, uint32_t transferred_length);

/* Under the xHCI lock: one transfer in flight, resubmitted from its completion. */
static void bulk_submit(uvc_camera_t *camera) {
    uvc_bulk_t *bulk = &camera->bulk;
    if (xhci_transfer_submit(camera->usb->controller, camera->usb->slot_id, camera->description.endpoint_address,
                             bulk->buffer_physical, bulk->transfer_bytes, bulk_complete, camera) != 0)
        video_queue_fail(&camera->video.queue);
}

/* A stop or unplug ends the stream; any other error fails it, since a halted endpoint needs a recovery that sleeps. */
static void bulk_complete(void *context, uint8_t completion_code, uint32_t transferred_length) {
    uvc_camera_t *camera = context;
    if (completion_code == XHCI_COMPLETION_DEVICE_STUCK) camera->stuck = 1;
    if (!camera->running) return;
    if (completion_code != XHCI_COMPLETION_SUCCESS && completion_code != XHCI_COMPLETION_SHORT_PACKET) {
        video_queue_fail(&camera->video.queue);
        return;
    }
    bulk_decode(camera, transferred_length);
    bulk_submit(camera);
}

static xhci_endpoint_reference_t bulk_reference(const uvc_camera_t *camera) {
    return (xhci_endpoint_reference_t){ camera->usb->controller, camera->usb->slot_id, camera->description.endpoint_address };
}

/* A buffer the device may still write is abandoned, never freed. */
static void bulk_buffer_release(uvc_camera_t *camera) {
    uvc_bulk_t *bulk = &camera->bulk;
    if (camera->stuck) serial_puts("[UVC] bulk transfer did not stop: its buffer stays allocated\n");
    else if (bulk->buffer) dma_free(bulk->buffer_physical, BULK_TRANSFER_PAGES);
    bulk->buffer = NULL;
    camera->stuck = 0;
}

static void bulk_stop(uvc_camera_t *camera) {
    xhci_endpoint_reference_t reference = bulk_reference(camera);
    if (xhci_transfer_cancel(&reference) != 0) camera->stuck = 1;
    if (!camera->stuck) xhci_endpoint_drop(&reference);
    bulk_buffer_release(camera);
}

static int bulk_start(uvc_camera_t *camera) {
    uvc_bulk_t *bulk = &camera->bulk;
    *bulk = (uvc_bulk_t){ .payload_maximum = uvc_payload_bytes(camera) };
    bulk->buffer = xhci_dma_allocate(camera->usb->controller, BULK_TRANSFER_PAGES, &bulk->buffer_physical);
    if (!bulk->buffer) return -ENOMEM;
    if (usb_endpoint_open(camera->usb, &camera->description.bulk_endpoint.descriptor) != 0) {
        bulk_buffer_release(camera);
        return -EIO;
    }
    uint32_t to_boundary = TRB_BOUNDARY - (uint32_t)(bulk->buffer_physical & (TRB_BOUNDARY - 1));
    bulk->transfer_bytes = to_boundary < BULK_TRANSFER_BYTES ? to_boundary : BULK_TRANSFER_BYTES;
    xhci_lock_acquire();
    camera->running = 1;
    bulk_submit(camera);
    xhci_lock_release();
    return 0;
}

/* ── Video device operations, under the video lock ────────────────────── */

int uvc_stream_start(video_device_t *video) {
    uvc_camera_t *camera = camera_of(video);
    camera->last_identifier = -1;
    camera->buffer = NULL;
    if (uvc_commit(camera) != 0) return -EIO;
    return camera->description.bulk ? bulk_start(camera) : isochronous_start(camera);
}

/* Callbacks see running cleared under the xHCI lock, so none resubmits or restarts once the transfers stop. */
void uvc_stream_stop(video_device_t *video) {
    uvc_camera_t *camera = camera_of(video);
    xhci_lock_acquire();
    camera->running = 0;
    xhci_lock_release();
    if (camera->description.bulk) bulk_stop(camera);
    else isochronous_stop(camera);
    camera->buffer = NULL;
}
