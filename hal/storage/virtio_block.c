/* hal/storage/virtio_block.c — virtio-blk over modern virtio-pci (virtio 1.x), one polled request queue (see docs/drivers/storage.md). */
#include "virtio_block.h"
#include "block/block.h"
#include "bus/pci.h"
#include "cpu/poll.h"
#include "mm/dma.h"
#include "mm/vmm.h"
#include "platform/serial.h"
#include <stddef.h>

#define VIRTIO_PCI_VENDOR                 0x1AF4
#define VIRTIO_BLOCK_DEVICE_TRANSITIONAL  0x1001
#define VIRTIO_BLOCK_DEVICE_MODERN        0x1042

#define VIRTIO_CAPABILITY_TYPE_OFFSET     3
#define VIRTIO_CAPABILITY_BAR_OFFSET      4
#define VIRTIO_CAPABILITY_REGION_OFFSET   8
#define VIRTIO_CAPABILITY_LENGTH_OFFSET   12
#define VIRTIO_CAPABILITY_NOTIFY_MULTIPLIER_OFFSET 16
#define VIRTIO_CAPABILITY_COMMON          1
#define VIRTIO_CAPABILITY_NOTIFY          2
#define VIRTIO_CAPABILITY_DEVICE          4
#define VIRTIO_BAR_COUNT                  6

#define VIRTIO_COMMON_DEVICE_FEATURE_SELECT 0x00
#define VIRTIO_COMMON_DEVICE_FEATURE        0x04
#define VIRTIO_COMMON_DRIVER_FEATURE_SELECT 0x08
#define VIRTIO_COMMON_DRIVER_FEATURE        0x0C
#define VIRTIO_COMMON_DEVICE_STATUS         0x14
#define VIRTIO_COMMON_QUEUE_SELECT          0x16
#define VIRTIO_COMMON_QUEUE_SIZE            0x18
#define VIRTIO_COMMON_QUEUE_MSIX_VECTOR     0x1A
#define VIRTIO_COMMON_QUEUE_ENABLE          0x1C
#define VIRTIO_COMMON_QUEUE_NOTIFY_OFFSET   0x1E
#define VIRTIO_COMMON_QUEUE_DESCRIPTOR      0x20
#define VIRTIO_COMMON_QUEUE_DRIVER          0x28
#define VIRTIO_COMMON_QUEUE_DEVICE          0x30

#define VIRTIO_STATUS_ACKNOWLEDGE         1
#define VIRTIO_STATUS_DRIVER              2
#define VIRTIO_STATUS_DRIVER_OK           4
#define VIRTIO_STATUS_FEATURES_OK         8
#define VIRTIO_FEATURE_VERSION_1_BIT      0                /* feature bit 32 = bit 0 of feature word 1 */
#define VIRTIO_BLOCK_FEATURE_READ_ONLY    (1u << 5)
#define VIRTIO_MSIX_NO_VECTOR             0xFFFF

#define VIRTQUEUE_DESCRIPTOR_NEXT         1
#define VIRTQUEUE_DESCRIPTOR_WRITE        2
#define VIRTQUEUE_AVAILABLE_NO_INTERRUPT  1
#define VIRTQUEUE_ENTRIES                 16
#define VIRTQUEUE_AVAILABLE_OFFSET        256
#define VIRTQUEUE_USED_OFFSET             512
#define VIRTIO_REQUEST_HEADER_OFFSET      2048
#define VIRTIO_REQUEST_STATUS_OFFSET      2064

#define VIRTIO_BLOCK_REQUEST_IN           0
#define VIRTIO_BLOCK_REQUEST_OUT          1
#define VIRTIO_BLOCK_STATUS_OK            0
#define VIRTIO_BLOCK_STATUS_PENDING       0xFF
#define VIRTIO_BLOCK_SECTOR_SIZE          512
#define VIRTIO_BLOCK_DEVICE_MAXIMUM       4
#define VIRTIO_RESET_TIMEOUT_MICROSECONDS   1000000
#define VIRTIO_REQUEST_TIMEOUT_MICROSECONDS 5000000

typedef struct {
    uint64_t address;
    uint32_t length;
    uint16_t flags;
    uint16_t next;
} virtqueue_descriptor_t;

typedef struct {
    uint16_t flags;
    uint16_t index;
    uint16_t ring[VIRTQUEUE_ENTRIES];
} virtqueue_available_t;

typedef struct {
    uint32_t id;
    uint32_t length;
} virtqueue_used_element_t;

typedef struct {
    uint16_t                 flags;
    uint16_t                 index;
    virtqueue_used_element_t ring[VIRTQUEUE_ENTRIES];
} virtqueue_used_t;

typedef struct {
    uint32_t type;
    uint32_t reserved;
    uint64_t sector;
} virtio_block_request_header_t;

typedef struct {
    volatile uint8_t  *common;
    volatile uint8_t  *device_configuration;
    volatile uint16_t *queue_notify;
    dma_buffer_t       ring_page;          /* descriptors, available ring, used ring, request header and status */
    uint16_t           queue_size;
    uint16_t           last_used_index;
} virtio_block_device_t;

static virtio_block_device_t virtio_block_devices[VIRTIO_BLOCK_DEVICE_MAXIMUM];
static int virtio_block_devices_used = 0;

static uint8_t common_read8(virtio_block_device_t *device, uint32_t offset) { return device->common[offset]; }
static uint16_t common_read16(virtio_block_device_t *device, uint32_t offset) { return *(volatile uint16_t *)(device->common + offset); }
static uint32_t common_read32(virtio_block_device_t *device, uint32_t offset) { return *(volatile uint32_t *)(device->common + offset); }
static void common_write8(virtio_block_device_t *device, uint32_t offset, uint8_t value) { device->common[offset] = value; }
static void common_write16(virtio_block_device_t *device, uint32_t offset, uint16_t value) { *(volatile uint16_t *)(device->common + offset) = value; }
static void common_write32(virtio_block_device_t *device, uint32_t offset, uint32_t value) { *(volatile uint32_t *)(device->common + offset) = value; }
static void common_write64(virtio_block_device_t *device, uint32_t offset, uint64_t value) {
    common_write32(device, offset, (uint32_t)value);
    common_write32(device, offset + 4, (uint32_t)(value >> 32));
}

static uint8_t *ring_bytes(virtio_block_device_t *device) { return (uint8_t *)device->ring_page.virtual_address; }

static void virtio_block_set_descriptor(virtqueue_descriptor_t *descriptor, uint64_t address, uint32_t length, uint16_t flags, uint16_t next) {
    descriptor->address = address;
    descriptor->length = length;
    descriptor->flags = flags;
    descriptor->next = next;
}

/* Queues a three-descriptor request (header, data, status) and polls the used ring for its completion. */
static int virtio_block_request(block_device_t *block_device, uint64_t first_sector, uint32_t sector_count,
                                uint64_t buffer_physical_address, uint32_t request_type) {
    virtio_block_device_t *device = (virtio_block_device_t *)block_device->driver_data;
    virtqueue_descriptor_t *descriptors = (virtqueue_descriptor_t *)ring_bytes(device);
    volatile virtqueue_available_t *available = (volatile virtqueue_available_t *)(ring_bytes(device) + VIRTQUEUE_AVAILABLE_OFFSET);
    volatile virtqueue_used_t *used = (volatile virtqueue_used_t *)(ring_bytes(device) + VIRTQUEUE_USED_OFFSET);
    virtio_block_request_header_t *header = (virtio_block_request_header_t *)(ring_bytes(device) + VIRTIO_REQUEST_HEADER_OFFSET);
    volatile uint8_t *status = ring_bytes(device) + VIRTIO_REQUEST_STATUS_OFFSET;
    uint64_t ring_physical = device->ring_page.physical_address;

    header->type = request_type;
    header->reserved = 0;
    header->sector = first_sector;
    *status = VIRTIO_BLOCK_STATUS_PENDING;
    uint16_t data_flags = VIRTQUEUE_DESCRIPTOR_NEXT | (request_type == VIRTIO_BLOCK_REQUEST_IN ? VIRTQUEUE_DESCRIPTOR_WRITE : 0);
    virtio_block_set_descriptor(&descriptors[0], ring_physical + VIRTIO_REQUEST_HEADER_OFFSET, sizeof(*header), VIRTQUEUE_DESCRIPTOR_NEXT, 1);
    virtio_block_set_descriptor(&descriptors[1], buffer_physical_address, sector_count * VIRTIO_BLOCK_SECTOR_SIZE, data_flags, 2);
    virtio_block_set_descriptor(&descriptors[2], ring_physical + VIRTIO_REQUEST_STATUS_OFFSET, 1, VIRTQUEUE_DESCRIPTOR_WRITE, 0);

    available->ring[available->index % device->queue_size] = 0;
    dma_memory_barrier();
    available->index = (uint16_t)(available->index + 1);
    dma_memory_barrier();
    *device->queue_notify = 0;

    if (!POLL_UNTIL(used->index != device->last_used_index, VIRTIO_REQUEST_TIMEOUT_MICROSECONDS)) return -1;
    device->last_used_index = used->index;
    return *status == VIRTIO_BLOCK_STATUS_OK ? 0 : -1;
}

static int virtio_block_read(block_device_t *device, uint64_t first_sector, uint32_t sector_count, uint64_t buffer_physical_address) {
    return virtio_block_request(device, first_sector, sector_count, buffer_physical_address, VIRTIO_BLOCK_REQUEST_IN);
}

static int virtio_block_write(block_device_t *device, uint64_t first_sector, uint32_t sector_count, uint64_t buffer_physical_address) {
    return virtio_block_request(device, first_sector, sector_count, buffer_physical_address, VIRTIO_BLOCK_REQUEST_OUT);
}

/* Walks the vendor capabilities and maps the common, notify and device configuration regions. */
static int virtio_block_map_regions(const pci_device_t *pci_device, virtio_block_device_t *device, uint32_t *notify_multiplier) {
    pci_bar_t bars[VIRTIO_BAR_COUNT];
    int bar_read[VIRTIO_BAR_COUNT] = {0};
    volatile uint8_t *notify_base = NULL;
    for (uint8_t capability = pci_find_capability(pci_device, PCI_CAPABILITY_VENDOR, 0); capability;
         capability = pci_find_capability(pci_device, PCI_CAPABILITY_VENDOR, capability)) {
        uint8_t type = pci_configuration_read8(pci_device, (uint8_t)(capability + VIRTIO_CAPABILITY_TYPE_OFFSET));
        uint8_t bar_index = pci_configuration_read8(pci_device, (uint8_t)(capability + VIRTIO_CAPABILITY_BAR_OFFSET));
        if (bar_index >= VIRTIO_BAR_COUNT ||
            (type != VIRTIO_CAPABILITY_COMMON && type != VIRTIO_CAPABILITY_NOTIFY && type != VIRTIO_CAPABILITY_DEVICE)) continue;
        if (!bar_read[bar_index]) bar_read[bar_index] = pci_read_bar(pci_device, bar_index, &bars[bar_index]) ? 1 : -1;
        if (bar_read[bar_index] < 0 || bars[bar_index].is_io_space) continue;
        uint32_t region_offset = pci_configuration_read32(pci_device, (uint8_t)(capability + VIRTIO_CAPABILITY_REGION_OFFSET));
        uint32_t region_length = pci_configuration_read32(pci_device, (uint8_t)(capability + VIRTIO_CAPABILITY_LENGTH_OFFSET));
        volatile uint8_t *region = (volatile uint8_t *)vmm_map_mmio(bars[bar_index].address + region_offset, region_length);
        if (type == VIRTIO_CAPABILITY_COMMON && !device->common) device->common = region;
        if (type == VIRTIO_CAPABILITY_DEVICE && !device->device_configuration) device->device_configuration = region;
        if (type == VIRTIO_CAPABILITY_NOTIFY && !notify_base) {
            notify_base = region;
            *notify_multiplier = pci_configuration_read32(pci_device, (uint8_t)(capability + VIRTIO_CAPABILITY_NOTIFY_MULTIPLIER_OFFSET));
        }
    }
    if (!device->common || !device->device_configuration || !notify_base) return 0;
    device->queue_notify = (volatile uint16_t *)notify_base;
    return 1;
}

static int virtio_block_setup_queue(virtio_block_device_t *device, uint32_t notify_multiplier) {
    common_write16(device, VIRTIO_COMMON_QUEUE_SELECT, 0);
    uint16_t device_queue_size = common_read16(device, VIRTIO_COMMON_QUEUE_SIZE);
    if (!device_queue_size || !dma_allocate(1, &device->ring_page)) return 0;
    device->queue_size = device_queue_size < VIRTQUEUE_ENTRIES ? device_queue_size : VIRTQUEUE_ENTRIES;
    ((virtqueue_available_t *)(ring_bytes(device) + VIRTQUEUE_AVAILABLE_OFFSET))->flags = VIRTQUEUE_AVAILABLE_NO_INTERRUPT;
    uint64_t ring_physical = device->ring_page.physical_address;
    common_write16(device, VIRTIO_COMMON_QUEUE_SIZE, device->queue_size);
    common_write16(device, VIRTIO_COMMON_QUEUE_MSIX_VECTOR, VIRTIO_MSIX_NO_VECTOR);
    common_write64(device, VIRTIO_COMMON_QUEUE_DESCRIPTOR, ring_physical);
    common_write64(device, VIRTIO_COMMON_QUEUE_DRIVER, ring_physical + VIRTQUEUE_AVAILABLE_OFFSET);
    common_write64(device, VIRTIO_COMMON_QUEUE_DEVICE, ring_physical + VIRTQUEUE_USED_OFFSET);
    uint16_t notify_offset = common_read16(device, VIRTIO_COMMON_QUEUE_NOTIFY_OFFSET);
    device->queue_notify = (volatile uint16_t *)((volatile uint8_t *)device->queue_notify + (uint32_t)notify_offset * notify_multiplier);
    common_write16(device, VIRTIO_COMMON_QUEUE_ENABLE, 1);
    return 1;
}

/* Status handshake from virtio 1.2 section 3.1.1; returns the device features word 0 or -1 on failure. */
static int64_t virtio_block_negotiate(virtio_block_device_t *device) {
    common_write8(device, VIRTIO_COMMON_DEVICE_STATUS, 0);
    if (!POLL_UNTIL(common_read8(device, VIRTIO_COMMON_DEVICE_STATUS) == 0, VIRTIO_RESET_TIMEOUT_MICROSECONDS)) return -1;
    common_write8(device, VIRTIO_COMMON_DEVICE_STATUS, VIRTIO_STATUS_ACKNOWLEDGE);
    common_write8(device, VIRTIO_COMMON_DEVICE_STATUS, VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER);
    common_write32(device, VIRTIO_COMMON_DEVICE_FEATURE_SELECT, 1);
    if (!(common_read32(device, VIRTIO_COMMON_DEVICE_FEATURE) & (1u << VIRTIO_FEATURE_VERSION_1_BIT))) return -1;
    common_write32(device, VIRTIO_COMMON_DEVICE_FEATURE_SELECT, 0);
    uint32_t features = common_read32(device, VIRTIO_COMMON_DEVICE_FEATURE);
    common_write32(device, VIRTIO_COMMON_DRIVER_FEATURE_SELECT, 0);
    common_write32(device, VIRTIO_COMMON_DRIVER_FEATURE, features & VIRTIO_BLOCK_FEATURE_READ_ONLY);
    common_write32(device, VIRTIO_COMMON_DRIVER_FEATURE_SELECT, 1);
    common_write32(device, VIRTIO_COMMON_DRIVER_FEATURE, 1u << VIRTIO_FEATURE_VERSION_1_BIT);
    uint8_t status = VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER | VIRTIO_STATUS_FEATURES_OK;
    common_write8(device, VIRTIO_COMMON_DEVICE_STATUS, status);
    if (!(common_read8(device, VIRTIO_COMMON_DEVICE_STATUS) & VIRTIO_STATUS_FEATURES_OK)) return -1;
    return features;
}

static void virtio_block_initialize_device(const pci_device_t *pci_device) {
    if (virtio_block_devices_used >= VIRTIO_BLOCK_DEVICE_MAXIMUM) return;
    virtio_block_device_t *device = &virtio_block_devices[virtio_block_devices_used];
    uint32_t notify_multiplier = 0;
    if (!virtio_block_map_regions(pci_device, device, &notify_multiplier)) {
        serial_puts("[virtio-blk] no modern virtio-pci capabilities\n");
        return;
    }
    pci_enable(pci_device, PCI_COMMAND_MEMORY_SPACE | PCI_COMMAND_BUS_MASTER);
    int64_t features = virtio_block_negotiate(device);
    if (features < 0 || !virtio_block_setup_queue(device, notify_multiplier)) {
        serial_puts("[virtio-blk] device setup failed\n");
        return;
    }
    common_write8(device, VIRTIO_COMMON_DEVICE_STATUS,
                  VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER | VIRTIO_STATUS_FEATURES_OK | VIRTIO_STATUS_DRIVER_OK);
    virtio_block_devices_used++;

    volatile uint32_t *capacity = (volatile uint32_t *)device->device_configuration;
    block_device_t description = {
        .driver_name = "virtio-blk",
        .sector_size = VIRTIO_BLOCK_SECTOR_SIZE,
        .sector_count = capacity[0] | ((uint64_t)capacity[1] << 32),
        .read = virtio_block_read,
        .write = (features & VIRTIO_BLOCK_FEATURE_READ_ONLY) ? NULL : virtio_block_write,
        .driver_data = device,
    };
    block_device_name_with_letter(description.name, "vd");
    block_device_register(&description);
}

void virtio_block_initialize(void) {
    static const uint16_t device_ids[] = { VIRTIO_BLOCK_DEVICE_MODERN, VIRTIO_BLOCK_DEVICE_TRANSITIONAL };
    for (unsigned id_index = 0; id_index < sizeof(device_ids) / sizeof(device_ids[0]); id_index++)
        for (const pci_device_t *device = pci_find_next_by_ids(VIRTIO_PCI_VENDOR, device_ids[id_index], NULL); device;
             device = pci_find_next_by_ids(VIRTIO_PCI_VENDOR, device_ids[id_index], device))
            virtio_block_initialize_device(device);
}
