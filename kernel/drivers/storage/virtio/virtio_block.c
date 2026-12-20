/* kernel/drivers/storage/virtio/virtio_block.c — virtio-blk over the shared modern virtio-pci transport, one interrupt-driven request queue (see docs/drivers/storage.md). */
#include "virtio_block.h"
#include "block/block.h"
#include "hal/bus/virtio.h"
#include "mm/physical/dma.h"
#include "compatibility/linux/linux_uapi.h"
#include "hal/platform/serial.h"
#include "sched/sched.h"
#include <stddef.h>

#define VIRTIO_BLOCK_FEATURE_READ_ONLY    (1u << 5)
#define VIRTIO_BLOCK_FEATURE_FLUSH        (1u << 9)
#define VIRTIO_BLOCK_FEATURE_DISCARD      (1u << 13)

#define VIRTQUEUE_ENTRIES                 16
#define VIRTIO_REQUEST_STATUS_OFFSET      16

#define VIRTIO_BLOCK_REQUEST_IN           0
#define VIRTIO_BLOCK_REQUEST_OUT          1
#define VIRTIO_BLOCK_REQUEST_FLUSH        4
#define VIRTIO_BLOCK_REQUEST_DISCARD      11
#define VIRTIO_DISCARD_SEGMENT_OFFSET     32   /* after the status byte in the request page */
#define VIRTIO_CONFIG_MAXIMUM_DISCARD_SECTORS 36   /* u32 in the device configuration space */
#define VIRTIO_BLOCK_STATUS_OK            0
#define VIRTIO_BLOCK_STATUS_PENDING       0xFF
#define VIRTIO_BLOCK_SECTOR_SIZE          512
#define VIRTIO_BLOCK_DEVICE_MAXIMUM       4

typedef struct {
    uint32_t type;
    uint32_t reserved;
    uint64_t sector;
} virtio_block_request_header_t;

typedef struct {
    virtio_device_t transport;
    virtqueue_t     queue;
    dma_buffer_t    request_page;          /* request header, then the status byte */
    wait_queue_t    completion_wait_queue;
    int             failed;                /* a request timed out: the device was reset and stays offline */
} virtio_block_device_t;

static virtio_block_device_t virtio_block_devices[VIRTIO_BLOCK_DEVICE_MAXIMUM];
static int virtio_block_devices_used = 0;

static void virtio_block_set_descriptor(volatile virtqueue_descriptor_t *descriptor, uint64_t address, uint32_t length, uint16_t flags, uint16_t next) {
    descriptor->address = address;
    descriptor->length = length;
    descriptor->flags = flags;
    descriptor->next = next;
}

static void virtio_block_interrupt(void *context) {
    virtio_block_device_t *device = context;
    wait_queue_wake_all(&device->completion_wait_queue);
}

static int virtio_block_request_completed(void *context) {
    return virtio_transport_queue_has_used(&((virtio_block_device_t *)context)->queue);
}

/* After a completed reset the device no longer uses the queue or the buffers (virtio 1.2 section 2.4); the disk stays offline. */
static int virtio_block_abandon(virtio_block_device_t *device) {
    serial_puts("[virtio-blk] request timed out, device reset and taken offline\n");
    device->failed = 1;
    return virtio_transport_reset(&device->transport) ? -1 : BLOCK_TRANSFER_DEVICE_STUCK;
}

typedef struct {
    uint64_t sector;
    uint32_t sector_count;
    uint32_t flags;
} virtio_block_discard_segment_t;

/* Makes the chain starting at descriptor 0 available and sleeps until the used-ring interrupt; 0 when the device reports success. */
static int virtio_block_execute(virtio_block_device_t *device, volatile uint8_t *status) {
    virtqueue_t *queue = &device->queue;
    virtio_transport_queue_make_available(queue, 0);
    virtio_transport_queue_notify(queue);
    uint32_t descriptor_index, length;
    if (!block_command_wait(&device->completion_wait_queue, virtio_block_request_completed, device, 0) ||
        !virtio_transport_queue_next_used(queue, &descriptor_index, &length) || descriptor_index != 0)
        return virtio_block_abandon(device);
    return *status == VIRTIO_BLOCK_STATUS_OK ? 0 : -1;
}

/* Queues a three-descriptor request (header, data, status) and sleeps until the used-ring interrupt. */
static int virtio_block_request(virtio_block_device_t *device, uint64_t first_sector, uint32_t sector_count,
                                uint64_t buffer_physical_address, uint32_t request_type) {
    virtqueue_t *queue = &device->queue;
    uint8_t *request_bytes = (uint8_t *)device->request_page.virtual_address;
    virtio_block_request_header_t *header = (virtio_block_request_header_t *)request_bytes;
    volatile uint8_t *status = request_bytes + VIRTIO_REQUEST_STATUS_OFFSET;
    uint64_t request_physical = device->request_page.physical_address;
    if (device->failed) return -1;

    header->type = request_type;
    header->reserved = 0;
    header->sector = first_sector;
    *status = VIRTIO_BLOCK_STATUS_PENDING;
    uint16_t data_flags = VIRTQUEUE_DESCRIPTOR_NEXT | (request_type == VIRTIO_BLOCK_REQUEST_IN ? VIRTQUEUE_DESCRIPTOR_WRITE : 0);
    uint16_t status_index = sector_count ? 2 : 1;   /* a flush has no data descriptor */
    virtio_block_set_descriptor(&queue->descriptors[0], request_physical, sizeof(*header), VIRTQUEUE_DESCRIPTOR_NEXT, 1);
    if (sector_count)
        virtio_block_set_descriptor(&queue->descriptors[1], buffer_physical_address, sector_count * VIRTIO_BLOCK_SECTOR_SIZE, data_flags, 2);
    virtio_block_set_descriptor(&queue->descriptors[status_index], request_physical + VIRTIO_REQUEST_STATUS_OFFSET, 1, VIRTQUEUE_DESCRIPTOR_WRITE, 0);
    return virtio_block_execute(device, status);
}

/* One discard segment: header, the segment (device-readable), status. */
static int virtio_block_discard(virtio_block_device_t *device, uint64_t first_sector, uint64_t sector_count) {
    virtqueue_t *queue = &device->queue;
    uint8_t *request_bytes = (uint8_t *)device->request_page.virtual_address;
    virtio_block_request_header_t *header = (virtio_block_request_header_t *)request_bytes;
    virtio_block_discard_segment_t *segment = (virtio_block_discard_segment_t *)(request_bytes + VIRTIO_DISCARD_SEGMENT_OFFSET);
    volatile uint8_t *status = request_bytes + VIRTIO_REQUEST_STATUS_OFFSET;
    uint64_t request_physical = device->request_page.physical_address;
    if (device->failed) return -1;
    *header = (virtio_block_request_header_t){ .type = VIRTIO_BLOCK_REQUEST_DISCARD };
    *segment = (virtio_block_discard_segment_t){ .sector = first_sector, .sector_count = (uint32_t)sector_count };
    *status = VIRTIO_BLOCK_STATUS_PENDING;
    virtio_block_set_descriptor(&queue->descriptors[0], request_physical, sizeof(*header), VIRTQUEUE_DESCRIPTOR_NEXT, 1);
    virtio_block_set_descriptor(&queue->descriptors[1], request_physical + VIRTIO_DISCARD_SEGMENT_OFFSET, sizeof(*segment), VIRTQUEUE_DESCRIPTOR_NEXT, 2);
    virtio_block_set_descriptor(&queue->descriptors[2], request_physical + VIRTIO_REQUEST_STATUS_OFFSET, 1, VIRTQUEUE_DESCRIPTOR_WRITE, 0);
    return virtio_block_execute(device, status);
}

/* Synchronous: one request at a time on the 16-entry queue, complete when this returns. */
static void virtio_block_submit(block_device_t *block_device, block_request_t *request) {
    virtio_block_device_t *device = block_device->driver_data;
    uint32_t sector_count = (uint32_t)request->sector_count;
    int result = -1;
    switch (request->operation) {
    case BLOCK_OPERATION_READ:
        result = virtio_block_request(device, request->first_sector, sector_count, request->buffer_physical_address, VIRTIO_BLOCK_REQUEST_IN);
        break;
    case BLOCK_OPERATION_WRITE:
        result = virtio_block_request(device, request->first_sector, sector_count, request->buffer_physical_address, VIRTIO_BLOCK_REQUEST_OUT);
        break;
    case BLOCK_OPERATION_FLUSH:
        result = virtio_block_request(device, 0, 0, 0, VIRTIO_BLOCK_REQUEST_FLUSH);
        break;
    case BLOCK_OPERATION_DISCARD:
        result = virtio_block_discard(device, request->first_sector, request->sector_count);
        break;
    }
    block_request_complete(request, result);
}

static int virtio_block_setup(const pci_device_t *pci_device, virtio_block_device_t *device, int64_t *features) {
    *features = virtio_transport_negotiate(&device->transport, VIRTIO_BLOCK_FEATURE_READ_ONLY | VIRTIO_BLOCK_FEATURE_FLUSH | VIRTIO_BLOCK_FEATURE_DISCARD);
    if (*features < 0 || !virtio_transport_attach_interrupt(pci_device, &device->transport, virtio_block_interrupt, device)) return 0;
    if (!dma_allocate(1, DMA_LIMIT_64_BIT, &device->request_page)) return 0;
    if (virtio_transport_setup_queue(&device->transport, 0, VIRTQUEUE_ENTRIES, &device->queue)) return 1;
    dma_free(device->request_page.physical_address, 1);
    return 0;
}

static int virtio_block_initialize_device(device_t *virtio_device, const pci_device_t *pci_device) {
    if (virtio_block_devices_used >= VIRTIO_BLOCK_DEVICE_MAXIMUM) return -ENOSPC;
    virtio_block_device_t *device = &virtio_block_devices[virtio_block_devices_used];
    if (!virtio_transport_map_regions(pci_device, &device->transport)) {
        serial_puts("[virtio-blk] no modern virtio-pci capabilities\n");
        return -ENODEV;
    }
    pci_enable(pci_device, PCI_COMMAND_MEMORY_SPACE | PCI_COMMAND_BUS_MASTER);
    int64_t features;
    if (!virtio_block_setup(pci_device, device, &features)) {
        virtio_transport_release(pci_device, &device->transport);
        serial_puts("[virtio-blk] device setup failed\n");
        return -EIO;
    }
    virtio_transport_set_driver_ok(&device->transport);
    virtio_block_devices_used++;
    virtio_device->driver_data = device;

    volatile uint32_t *capacity = (volatile uint32_t *)device->transport.device_configuration;
    block_device_t description = {
        .driver_name = "virtio-blk",
        .sector_size = VIRTIO_BLOCK_SECTOR_SIZE,
        .sector_count = capacity[0] | ((uint64_t)capacity[1] << 32),
        .submit = virtio_block_submit,
        .read_only = (features & VIRTIO_BLOCK_FEATURE_READ_ONLY) != 0,
        .volatile_write_cache = (features & VIRTIO_BLOCK_FEATURE_FLUSH) != 0,
        .discard_supported = (features & VIRTIO_BLOCK_FEATURE_DISCARD) != 0,
        .maximum_discard_sectors = *(volatile uint32_t *)(device->transport.device_configuration + VIRTIO_CONFIG_MAXIMUM_DISCARD_SECTORS),
        .driver_data = device,
    };
    block_device_name_with_letter(description.name, "vd");
    block_device_register(&description);
    return 0;
}

static int virtio_block_probe(device_t *device) {
    return virtio_block_initialize_device(device, virtio_pci_device_of(device));
}

/* The block layer holds every transfer while devices sleep, so the queue is idle here. */
static int virtio_block_suspend(device_t *device) {
    virtio_block_device_t *block = device->driver_data;
    return virtio_transport_reset(&block->transport) ? 0 : -EIO;
}

static int virtio_block_resume(device_t *device) {
    virtio_block_device_t *block = device->driver_data;
    if (!virtio_transport_restore(&block->transport) || !virtio_transport_restore_queue(&block->transport, &block->queue)) {
        block->failed = 1;
        serial_puts("[virtio-blk] resume failed, device offline\n");
        return -EIO;
    }
    virtio_transport_set_driver_ok(&block->transport);
    return 0;
}

static const device_power_operations_t virtio_block_power = { .suspend = virtio_block_suspend, .resume = virtio_block_resume };

static const virtio_device_id_t virtio_block_identifiers[] = { VIRTIO_ID_BLOCK, 0 };
static device_driver_t virtio_block_driver = {
    .name = "virtio_blk", .bus = &virtio_bus_type, .identifiers = virtio_block_identifiers, .probe = virtio_block_probe,
    .power = &virtio_block_power,
};

void virtio_block_initialize(void) { driver_register(&virtio_block_driver); }
