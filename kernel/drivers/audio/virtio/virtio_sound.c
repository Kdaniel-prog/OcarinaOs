/* kernel/drivers/audio/virtio/virtio_sound.c — virtio-snd (virtio 1.2 section 5.14): PCM streams as a /dev/snd card, messages queued as the application fills the ring (see docs/drivers/audio.md). */
#include "virtio_sound.h"
#include "drivers/audio/alsa/sound_card.h"
#include "hal/bus/virtio.h"
#include "hal/platform/serial.h"
#include "hal/platform/time/system_timer.h"
#include "mm/heap/heap.h"
#include "sched/sched.h"
#include <stddef.h>

#define ENODEV 19
#define ENOMEM 12
#define EIO 5
#define VIRTIO_SOUND_CONTROL_QUEUE      0
#define VIRTIO_SOUND_TRANSMIT_QUEUE     2
#define VIRTIO_SOUND_RECEIVE_QUEUE      3
#define VIRTIO_SOUND_QUEUE_SIZE         64
#define VIRTIO_SOUND_CONFIG_STREAMS     4
#define VIRTIO_SOUND_STREAMS_MAXIMUM    8

#define VIRTIO_SOUND_PCM_INFO           0x0100
#define VIRTIO_SOUND_PCM_SET_PARAMS     0x0101
#define VIRTIO_SOUND_PCM_PREPARE        0x0102
#define VIRTIO_SOUND_PCM_RELEASE        0x0103
#define VIRTIO_SOUND_PCM_START          0x0104
#define VIRTIO_SOUND_PCM_STOP           0x0105
#define VIRTIO_SOUND_STATUS_OK          0x8000
#define VIRTIO_SOUND_DIRECTION_OUTPUT   0
#define VIRTIO_SOUND_FORMAT_S16         5
#define VIRTIO_SOUND_RATE_44100         6
#define VIRTIO_SOUND_RATE_48000         7

#define CONTROL_REQUEST_OFFSET          0
#define CONTROL_RESPONSE_OFFSET         2048
#define CONTROL_TIMEOUT_TICKS           (SYSTEM_TIMER_TICKS_PER_SECOND + 1)
#define MESSAGE_DESCRIPTORS             3          /* header, data, status */
#define MESSAGE_SLOTS                   (VIRTIO_SOUND_QUEUE_SIZE / MESSAGE_DESCRIPTORS)
#define MESSAGE_RECORD_BYTES            16         /* 4-byte xfer header, then the 8-byte status */
#define MESSAGE_STATUS_OFFSET           8

typedef struct __attribute__((packed)) {
    uint32_t code;
    uint32_t start_id;
    uint32_t count;
    uint32_t size;
} virtio_sound_query_t;

typedef struct __attribute__((packed)) {
    uint32_t function_node;
    uint32_t features;
    uint64_t formats;
    uint64_t rates;
    uint8_t  direction;
    uint8_t  channels_minimum;
    uint8_t  channels_maximum;
    uint8_t  padding[5];
} virtio_sound_pcm_info_t;

typedef struct __attribute__((packed)) {
    uint32_t code;
    uint32_t stream_id;
    uint32_t buffer_bytes;
    uint32_t period_bytes;
    uint32_t features;
    uint8_t  channels;
    uint8_t  format;
    uint8_t  rate;
    uint8_t  padding;
} virtio_sound_set_params_t;

typedef struct {
    int      prepared;
    int      running;
    uint32_t stream_id;
    uint64_t buffer_physical;
    uint32_t buffer_bytes;
    uint32_t period_bytes;
    uint8_t  rate;                     /* VIRTIO_SOUND_RATE_* */
    uint64_t submitted_bytes;          /* since prepare */
    uint64_t completed_bytes;
    uint64_t application_bytes;
    uint32_t slot_length[MESSAGE_SLOTS];  /* 0 = free */
} virtio_sound_stream_t;

typedef struct {
    const pci_device_t   *pci_device;
    virtio_device_t       transport;
    virtqueue_t           control_queue;
    virtqueue_t           queues[SOUND_DIRECTION_COUNT];   /* transmit, receive */
    dma_buffer_t          control_page;
    dma_buffer_t          message_page;
    wait_queue_t          control_wait_queue;
    virtio_sound_stream_t streams[SOUND_DIRECTION_COUNT];
    sound_card_t          card;
} virtio_sound_device_t;

static int control_completed(void *context) {
    return virtio_transport_queue_has_used(&((virtio_sound_device_t *)context)->control_queue);
}

/* One request/response pair on the control queue; sleeps until the device answers. Returns 0 on VIRTIO_SND_S_OK. */
static int control_request(virtio_sound_device_t *device, const void *request, uint32_t request_length, uint32_t response_length) {
    uint8_t *page = device->control_page.virtual_address;
    for (uint32_t byte = 0; byte < request_length; byte++) page[CONTROL_REQUEST_OFFSET + byte] = ((const uint8_t *)request)[byte];
    *(volatile uint32_t *)(page + CONTROL_RESPONSE_OFFSET) = 0;
    virtqueue_t *queue = &device->control_queue;
    queue->descriptors[0] = (virtqueue_descriptor_t){ device->control_page.physical_address + CONTROL_REQUEST_OFFSET, request_length,
                                                      VIRTQUEUE_DESCRIPTOR_NEXT, 1 };
    queue->descriptors[1] = (virtqueue_descriptor_t){ device->control_page.physical_address + CONTROL_RESPONSE_OFFSET, response_length,
                                                      VIRTQUEUE_DESCRIPTOR_WRITE, 0 };
    virtio_transport_queue_make_available(queue, 0);
    virtio_transport_queue_notify(queue);
    if (!wait_queue_wait_timeout(&device->control_wait_queue, control_completed, device, tick_count + CONTROL_TIMEOUT_TICKS)) return -1;
    uint32_t descriptor_index, length;
    virtio_transport_queue_next_used(queue, &descriptor_index, &length);
    return *(volatile uint32_t *)(page + CONTROL_RESPONSE_OFFSET) == VIRTIO_SOUND_STATUS_OK ? 0 : -1;
}

static int stream_command(virtio_sound_device_t *device, uint32_t code, uint32_t stream_id) {
    uint32_t request[2] = { code, stream_id };
    return control_request(device, request, sizeof(request), sizeof(uint32_t));
}

/* ── Messages: each carries one chunk of the ring, never across a period or the buffer end ── */

static uint8_t *message_record(virtio_sound_device_t *device, int direction, int slot) {
    return (uint8_t *)device->message_page.virtual_address + ((uint32_t)direction * MESSAGE_SLOTS + (uint32_t)slot) * MESSAGE_RECORD_BYTES;
}

static uint64_t message_record_physical(virtio_sound_device_t *device, int direction, int slot) {
    return device->message_page.physical_address + ((uint32_t)direction * MESSAGE_SLOTS + (uint32_t)slot) * MESSAGE_RECORD_BYTES;
}

static void messages_submit(virtio_sound_device_t *device, int direction) {
    virtio_sound_stream_t *stream = &device->streams[direction];
    virtqueue_t *queue = &device->queues[direction];
    uint64_t limit = direction == SOUND_DIRECTION_PLAYBACK ? stream->application_bytes : stream->application_bytes + stream->buffer_bytes;
    int notify = 0;
    for (int slot = 0; slot < MESSAGE_SLOTS && stream->submitted_bytes < limit; slot++) {
        if (stream->slot_length[slot]) continue;
        uint32_t offset = (uint32_t)(stream->submitted_bytes % stream->buffer_bytes);
        uint64_t length = stream->period_bytes - offset % stream->period_bytes;
        if (length > limit - stream->submitted_bytes) length = limit - stream->submitted_bytes;
        uint16_t first = (uint16_t)(slot * MESSAGE_DESCRIPTORS);
        *(uint32_t *)message_record(device, direction, slot) = stream->stream_id;
        queue->descriptors[first] = (virtqueue_descriptor_t){ message_record_physical(device, direction, slot), sizeof(uint32_t),
                                                              VIRTQUEUE_DESCRIPTOR_NEXT, (uint16_t)(first + 1) };
        queue->descriptors[first + 1] = (virtqueue_descriptor_t){ stream->buffer_physical + offset, (uint32_t)length,
            (uint16_t)(VIRTQUEUE_DESCRIPTOR_NEXT | (direction == SOUND_DIRECTION_CAPTURE ? VIRTQUEUE_DESCRIPTOR_WRITE : 0)), (uint16_t)(first + 2) };
        queue->descriptors[first + 2] = (virtqueue_descriptor_t){ message_record_physical(device, direction, slot) + MESSAGE_STATUS_OFFSET,
                                                                  2 * sizeof(uint32_t), VIRTQUEUE_DESCRIPTOR_WRITE, 0 };
        stream->slot_length[slot] = (uint32_t)length;
        stream->submitted_bytes += length;
        virtio_transport_queue_make_available(queue, first);
        notify = 1;
    }
    if (notify) virtio_transport_queue_notify(queue);
}

/* Completed messages advance the position; crossing a period boundary is one period interrupt. */
static void messages_collect(virtio_sound_device_t *device, int direction) {
    virtio_sound_stream_t *stream = &device->streams[direction];
    uint32_t descriptor_index, length;
    while (virtio_transport_queue_next_used(&device->queues[direction], &descriptor_index, &length)) {
        uint32_t slot = descriptor_index / MESSAGE_DESCRIPTORS;
        if (slot >= MESSAGE_SLOTS || !stream->slot_length[slot]) continue;
        uint64_t before = stream->completed_bytes / stream->period_bytes;
        stream->completed_bytes += stream->slot_length[slot];
        stream->slot_length[slot] = 0;
        for (uint64_t period = before; period < stream->completed_bytes / stream->period_bytes; period++)
            sound_period_elapsed(&device->card, direction);
    }
}

/* RELEASE returns every queued message; they are dropped, not counted. */
static void stream_release(virtio_sound_device_t *device, int direction) {
    virtio_sound_stream_t *stream = &device->streams[direction];
    if (!stream->prepared) return;
    stream_command(device, VIRTIO_SOUND_PCM_RELEASE, stream->stream_id);
    uint32_t descriptor_index, length;
    while (virtio_transport_queue_next_used(&device->queues[direction], &descriptor_index, &length)) {}
    for (int slot = 0; slot < MESSAGE_SLOTS; slot++) stream->slot_length[slot] = 0;
    stream->prepared = 0;
}

/* ── Sound card operations ────────────────────────────────────────────── */

static virtio_sound_device_t *device_of(sound_card_t *card) { return card->driver_data; }

/* SET_PARAMS and PREPARE from the stream's geometry: at prepare time and again after a resume. */
static int stream_configure(virtio_sound_device_t *device, const virtio_sound_stream_t *stream) {
    virtio_sound_set_params_t params = {
        VIRTIO_SOUND_PCM_SET_PARAMS, stream->stream_id, stream->buffer_bytes, stream->period_bytes, 0, SOUND_CHANNELS,
        VIRTIO_SOUND_FORMAT_S16, stream->rate, 0,
    };
    if (control_request(device, &params, sizeof(params), sizeof(uint32_t)) != 0) return -1;
    return stream_command(device, VIRTIO_SOUND_PCM_PREPARE, stream->stream_id);
}

static int virtio_sound_prepare(sound_card_t *card, int direction, const sound_stream_setup_t *setup) {
    virtio_sound_device_t *device = device_of(card);
    virtio_sound_stream_t *stream = &device->streams[direction];
    stream_release(device, direction);
    stream->buffer_physical = setup->buffer_physical;
    stream->buffer_bytes = setup->buffer_bytes;
    stream->period_bytes = setup->period_bytes;
    stream->rate = setup->rate == 44100 ? VIRTIO_SOUND_RATE_44100 : VIRTIO_SOUND_RATE_48000;
    if (stream_configure(device, stream) != 0) return -1;
    stream->prepared = 1;
    stream->submitted_bytes = stream->completed_bytes = stream->application_bytes = 0;
    return 0;
}

static void virtio_sound_start(sound_card_t *card, int direction) {
    virtio_sound_device_t *device = device_of(card);
    device->streams[direction].running = 1;
    messages_submit(device, direction);
    stream_command(device, VIRTIO_SOUND_PCM_START, device->streams[direction].stream_id);
}

static void virtio_sound_stop(sound_card_t *card, int direction) {
    virtio_sound_device_t *device = device_of(card);
    device->streams[direction].running = 0;
    stream_command(device, VIRTIO_SOUND_PCM_STOP, device->streams[direction].stream_id);
}

static uint32_t virtio_sound_position(sound_card_t *card, int direction) {
    const virtio_sound_stream_t *stream = &device_of(card)->streams[direction];
    return stream->buffer_bytes ? (uint32_t)(stream->completed_bytes % stream->buffer_bytes) : 0;
}

static void virtio_sound_close(sound_card_t *card, int direction) {
    stream_release(device_of(card), direction);
}

static void virtio_sound_application_moved(sound_card_t *card, int direction, uint64_t application_frames) {
    virtio_sound_device_t *device = device_of(card);
    virtio_sound_stream_t *stream = &device->streams[direction];
    stream->application_bytes = application_frames * SOUND_FRAME_BYTES;
    if (stream->running) messages_submit(device, direction);
}

static void virtio_sound_service(sound_card_t *card) {
    virtio_sound_device_t *device = device_of(card);
    for (int direction = 0; direction < SOUND_DIRECTION_COUNT; direction++) {
        if (!device->streams[direction].prepared) continue;
        messages_collect(device, direction);
        if (device->streams[direction].running) messages_submit(device, direction);
    }
}

static const sound_card_operations_t virtio_sound_operations = {
    .stream_prepare = virtio_sound_prepare,
    .stream_start = virtio_sound_start,
    .stream_stop = virtio_sound_stop,
    .stream_position = virtio_sound_position,
    .stream_close = virtio_sound_close,
    .stream_application_moved = virtio_sound_application_moved,
    .service = virtio_sound_service,
};

static void virtio_sound_interrupt(void *context) {
    virtio_sound_device_t *device = context;
    wait_queue_wake_all(&device->control_wait_queue);
    if (virtio_transport_queue_has_used(&device->queues[SOUND_DIRECTION_PLAYBACK]) ||
        virtio_transport_queue_has_used(&device->queues[SOUND_DIRECTION_CAPTURE]))
        sound_card_interrupt();
}

/* Takes the first output and the first input stream that offer S16 stereo at 44.1 or 48 kHz. */
static int streams_discover(virtio_sound_device_t *device) {
    uint32_t stream_count = *(volatile uint32_t *)(device->transport.device_configuration + VIRTIO_SOUND_CONFIG_STREAMS);
    if (stream_count > VIRTIO_SOUND_STREAMS_MAXIMUM) stream_count = VIRTIO_SOUND_STREAMS_MAXIMUM;
    if (!stream_count) return 0;
    virtio_sound_query_t query = { VIRTIO_SOUND_PCM_INFO, 0, stream_count, sizeof(virtio_sound_pcm_info_t) };
    if (control_request(device, &query, sizeof(query), sizeof(uint32_t) + stream_count * sizeof(virtio_sound_pcm_info_t)) != 0) return 0;
    const virtio_sound_pcm_info_t *infos =
        (const virtio_sound_pcm_info_t *)((uint8_t *)device->control_page.virtual_address + CONTROL_RESPONSE_OFFSET + sizeof(uint32_t));
    device->card.rates = 0;
    for (uint32_t stream_id = 0; stream_id < stream_count; stream_id++) {
        const virtio_sound_pcm_info_t *info = &infos[stream_id];
        int direction = info->direction == VIRTIO_SOUND_DIRECTION_OUTPUT ? SOUND_DIRECTION_PLAYBACK : SOUND_DIRECTION_CAPTURE;
        uint32_t rates = ((info->rates >> VIRTIO_SOUND_RATE_44100) & 1 ? SOUND_RATE_44100 : 0) |
                         ((info->rates >> VIRTIO_SOUND_RATE_48000) & 1 ? SOUND_RATE_48000 : 0);
        if (device->card.has_direction[direction] || !((info->formats >> VIRTIO_SOUND_FORMAT_S16) & 1) || !rates ||
            info->channels_minimum > SOUND_CHANNELS || info->channels_maximum < SOUND_CHANNELS) continue;
        device->card.has_direction[direction] = 1;
        device->card.rates = device->card.rates ? device->card.rates & rates : rates;
        device->streams[direction].stream_id = stream_id;
    }
    return device->card.rates != 0;
}

static int virtio_sound_setup(virtio_sound_device_t *device) {
    if (virtio_transport_negotiate(&device->transport, 0) < 0 ||
        !virtio_transport_attach_interrupt(device->pci_device, &device->transport, virtio_sound_interrupt, device) ||
        !virtio_transport_setup_queue(&device->transport, VIRTIO_SOUND_CONTROL_QUEUE, VIRTIO_SOUND_QUEUE_SIZE, &device->control_queue) ||
        !virtio_transport_setup_queue(&device->transport, VIRTIO_SOUND_TRANSMIT_QUEUE, VIRTIO_SOUND_QUEUE_SIZE, &device->queues[SOUND_DIRECTION_PLAYBACK]) ||
        !virtio_transport_setup_queue(&device->transport, VIRTIO_SOUND_RECEIVE_QUEUE, VIRTIO_SOUND_QUEUE_SIZE, &device->queues[SOUND_DIRECTION_CAPTURE]) ||
        device->queues[SOUND_DIRECTION_PLAYBACK].size < VIRTIO_SOUND_QUEUE_SIZE ||
        device->queues[SOUND_DIRECTION_CAPTURE].size < VIRTIO_SOUND_QUEUE_SIZE ||
        !dma_allocate(1, DMA_LIMIT_64_BIT, &device->control_page) || !dma_allocate(1, DMA_LIMIT_64_BIT, &device->message_page))
        return 0;
    virtio_transport_set_driver_ok(&device->transport);
    return streams_discover(device);
}

static void virtio_sound_release(virtio_sound_device_t *device) {
    virtio_transport_release(device->pci_device, &device->transport);
    if (device->control_page.virtual_address) dma_free(device->control_page.physical_address, 1);
    if (device->message_page.virtual_address) dma_free(device->message_page.physical_address, 1);
    virtio_transport_free_queue(&device->control_queue);
    for (int direction = 0; direction < SOUND_DIRECTION_COUNT; direction++) virtio_transport_free_queue(&device->queues[direction]);
    kfree(device);
}

static int virtio_sound_probe(device_t *virtio_device) {
    const pci_device_t *pci_device = virtio_pci_device_of(virtio_device);
    virtio_sound_device_t *device = kmalloc(sizeof(virtio_sound_device_t));
    if (!device) return -ENOMEM;
    for (size_t offset = 0; offset < sizeof(*device); offset++) ((uint8_t *)device)[offset] = 0;
    device->pci_device = pci_device;
    device->control_wait_queue = (wait_queue_t)WAIT_QUEUE_INITIALIZER;
    pci_enable(pci_device, PCI_COMMAND_MEMORY_SPACE | PCI_COMMAND_BUS_MASTER);
    if (!virtio_transport_map_regions(pci_device, &device->transport) || !virtio_sound_setup(device)) {
        serial_puts("[virtio-snd] device setup failed\n");
        virtio_sound_release(device);
        return -ENODEV;
    }
    device->card.driver = "VirtIO";
    device->card.name = "VirtIO SoundCard";
    device->card.long_name = "VirtIO SoundCard (virtio-snd)";
    device->card.mixer_name = "virtio-snd";
    device->card.operations = &virtio_sound_operations;
    device->card.driver_data = device;
    device->card.dma_limit = DMA_LIMIT_64_BIT;
    device->card.parent = virtio_device;
    // Nodes created before a failure keep pointing at the card, so the device stays allocated either way.
    if (sound_card_register(&device->card) != 0) serial_puts("[virtio-snd] /dev/snd registration failed\n");
    virtio_device->driver_data = device;
    return 0;
}

/* In-flight messages are sent again after the resume; the card lock is held until then (no PCM call meets the reset device). */
static int virtio_sound_suspend(device_t *virtio_device) {
    virtio_sound_device_t *device = virtio_device->driver_data;
    sleep_lock_acquire(&device->card.lock);
    for (int direction = 0; direction < SOUND_DIRECTION_COUNT; direction++) {
        virtio_sound_stream_t *stream = &device->streams[direction];
        stream->submitted_bytes = stream->completed_bytes;
        for (int slot = 0; slot < MESSAGE_SLOTS; slot++) stream->slot_length[slot] = 0;
    }
    if (virtio_transport_reset(&device->transport)) return 0;
    sleep_lock_release(&device->card.lock);   // a failed suspend gets no resume
    return -EIO;
}

static int virtio_sound_restore(virtio_sound_device_t *device) {
    virtio_device_t *transport = &device->transport;
    if (!virtio_transport_restore(transport) || !virtio_transport_restore_queue(transport, &device->control_queue)) return -EIO;
    for (int direction = 0; direction < SOUND_DIRECTION_COUNT; direction++)
        if (!virtio_transport_restore_queue(transport, &device->queues[direction])) return -EIO;
    virtio_transport_set_driver_ok(transport);
    for (int direction = 0; direction < SOUND_DIRECTION_COUNT; direction++) {
        virtio_sound_stream_t *stream = &device->streams[direction];
        if (!stream->prepared) continue;
        if (stream_configure(device, stream) != 0) return -EIO;
        if (!stream->running) continue;
        messages_submit(device, direction);
        stream_command(device, VIRTIO_SOUND_PCM_START, stream->stream_id);
    }
    return 0;
}

static int virtio_sound_resume(device_t *virtio_device) {
    virtio_sound_device_t *device = virtio_device->driver_data;
    int result = virtio_sound_restore(device);
    sleep_lock_release(&device->card.lock);
    if (result) serial_puts("[virtio-snd] resume failed\n");
    return result;
}

static const device_power_operations_t virtio_sound_power = { .suspend = virtio_sound_suspend, .resume = virtio_sound_resume };

static const virtio_device_id_t virtio_sound_identifiers[] = { VIRTIO_ID_SOUND, 0 };
static device_driver_t virtio_sound_driver = {
    .name = "virtio_snd", .bus = &virtio_bus_type, .identifiers = virtio_sound_identifiers, .probe = virtio_sound_probe,
    .power = &virtio_sound_power,
};

void virtio_sound_initialize(void) { driver_register(&virtio_sound_driver); }
