/* hal/bus/virtio.c — modern virtio-pci transport (virtio 1.x) and split virtqueues, shared by the virtio drivers. */
#include "virtio.h"
#include "cpu/poll.h"
#include "mm/vmm.h"
#include <stddef.h>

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
#define VIRTIO_STATUS_FAILED              128
#define VIRTIO_FEATURE_VERSION_1          (1u << 0)   /* feature bit 32 = bit 0 of feature word 1 */
#define VIRTIO_MSIX_NO_VECTOR             0xFFFF
#define VIRTQUEUE_AVAILABLE_NO_INTERRUPT  1
#define VIRTQUEUE_USED_ALIGNMENT          4
#define VIRTIO_PAGE_SIZE                  4096
#define VIRTIO_RESET_TIMEOUT_MICROSECONDS 1000000

static uint8_t common_read8(virtio_device_t *device, uint32_t offset) { return device->common[offset]; }
static uint16_t common_read16(virtio_device_t *device, uint32_t offset) { return *(volatile uint16_t *)(device->common + offset); }
static uint32_t common_read32(virtio_device_t *device, uint32_t offset) { return *(volatile uint32_t *)(device->common + offset); }
static void common_write8(virtio_device_t *device, uint32_t offset, uint8_t value) { device->common[offset] = value; }
static void common_write16(virtio_device_t *device, uint32_t offset, uint16_t value) { *(volatile uint16_t *)(device->common + offset) = value; }
static void common_write32(virtio_device_t *device, uint32_t offset, uint32_t value) { *(volatile uint32_t *)(device->common + offset) = value; }
static void common_write64(virtio_device_t *device, uint32_t offset, uint64_t value) {
    common_write32(device, offset, (uint32_t)value);
    common_write32(device, offset + 4, (uint32_t)(value >> 32));
}

int virtio_transport_map_regions(const pci_device_t *pci_device, virtio_device_t *device) {
    pci_bar_t bars[VIRTIO_BAR_COUNT];
    int bar_read[VIRTIO_BAR_COUNT] = {0};
    device->common = device->notify_base = device->device_configuration = NULL;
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
        if (type == VIRTIO_CAPABILITY_NOTIFY && !device->notify_base) {
            device->notify_base = region;
            device->notify_multiplier = pci_configuration_read32(pci_device, (uint8_t)(capability + VIRTIO_CAPABILITY_NOTIFY_MULTIPLIER_OFFSET));
        }
    }
    return device->common && device->notify_base && device->device_configuration;
}

int64_t virtio_transport_negotiate(virtio_device_t *device, uint32_t wanted_features) {
    common_write8(device, VIRTIO_COMMON_DEVICE_STATUS, 0);
    if (!POLL_UNTIL(common_read8(device, VIRTIO_COMMON_DEVICE_STATUS) == 0, VIRTIO_RESET_TIMEOUT_MICROSECONDS)) return -1;
    common_write8(device, VIRTIO_COMMON_DEVICE_STATUS, VIRTIO_STATUS_ACKNOWLEDGE);
    common_write8(device, VIRTIO_COMMON_DEVICE_STATUS, VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER);
    common_write32(device, VIRTIO_COMMON_DEVICE_FEATURE_SELECT, 1);
    if (!(common_read32(device, VIRTIO_COMMON_DEVICE_FEATURE) & VIRTIO_FEATURE_VERSION_1)) return -1;
    common_write32(device, VIRTIO_COMMON_DEVICE_FEATURE_SELECT, 0);
    uint32_t accepted_features = common_read32(device, VIRTIO_COMMON_DEVICE_FEATURE) & wanted_features;
    common_write32(device, VIRTIO_COMMON_DRIVER_FEATURE_SELECT, 0);
    common_write32(device, VIRTIO_COMMON_DRIVER_FEATURE, accepted_features);
    common_write32(device, VIRTIO_COMMON_DRIVER_FEATURE_SELECT, 1);
    common_write32(device, VIRTIO_COMMON_DRIVER_FEATURE, VIRTIO_FEATURE_VERSION_1);
    common_write8(device, VIRTIO_COMMON_DEVICE_STATUS, VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER | VIRTIO_STATUS_FEATURES_OK);
    if (!(common_read8(device, VIRTIO_COMMON_DEVICE_STATUS) & VIRTIO_STATUS_FEATURES_OK)) return -1;
    return accepted_features;
}

/* One DMA block: descriptor table, available ring, then the used ring at the next 4-byte boundary. */
int virtio_transport_setup_queue(virtio_device_t *device, uint16_t queue_index, uint16_t maximum_size, virtqueue_t *queue) {
    common_write16(device, VIRTIO_COMMON_QUEUE_SELECT, queue_index);
    uint16_t device_size = common_read16(device, VIRTIO_COMMON_QUEUE_SIZE);
    if (!device_size) return 0;
    uint16_t size = device_size < maximum_size ? device_size : maximum_size;
    uint64_t available_offset = (uint64_t)size * sizeof(virtqueue_descriptor_t);
    uint64_t used_offset = (available_offset + sizeof(virtqueue_available_t) + (uint64_t)size * sizeof(uint16_t) + VIRTQUEUE_USED_ALIGNMENT - 1)
                           & ~(uint64_t)(VIRTQUEUE_USED_ALIGNMENT - 1);
    uint64_t total_size = used_offset + sizeof(virtqueue_used_t) + (uint64_t)size * sizeof(virtqueue_used_element_t);
    dma_buffer_t memory;
    if (!dma_allocate((total_size + VIRTIO_PAGE_SIZE - 1) / VIRTIO_PAGE_SIZE, &memory)) return 0;

    uint8_t *base = memory.virtual_address;
    queue->descriptors = (volatile virtqueue_descriptor_t *)base;
    queue->available = (volatile virtqueue_available_t *)(base + available_offset);
    queue->used = (volatile virtqueue_used_t *)(base + used_offset);
    queue->size = size;
    queue->queue_index = queue_index;
    queue->last_used_index = 0;
    queue->available->flags = VIRTQUEUE_AVAILABLE_NO_INTERRUPT;
    uint16_t notify_offset = common_read16(device, VIRTIO_COMMON_QUEUE_NOTIFY_OFFSET);
    queue->notify_register = (volatile uint16_t *)(device->notify_base + (uint32_t)notify_offset * device->notify_multiplier);

    common_write16(device, VIRTIO_COMMON_QUEUE_SIZE, size);
    common_write16(device, VIRTIO_COMMON_QUEUE_MSIX_VECTOR, VIRTIO_MSIX_NO_VECTOR);
    common_write64(device, VIRTIO_COMMON_QUEUE_DESCRIPTOR, memory.physical_address);
    common_write64(device, VIRTIO_COMMON_QUEUE_DRIVER, memory.physical_address + available_offset);
    common_write64(device, VIRTIO_COMMON_QUEUE_DEVICE, memory.physical_address + used_offset);
    common_write16(device, VIRTIO_COMMON_QUEUE_ENABLE, 1);
    return 1;
}

void virtio_transport_set_driver_ok(virtio_device_t *device) {
    common_write8(device, VIRTIO_COMMON_DEVICE_STATUS,
                  VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER | VIRTIO_STATUS_FEATURES_OK | VIRTIO_STATUS_DRIVER_OK);
}

void virtio_transport_set_failed(virtio_device_t *device) {
    common_write8(device, VIRTIO_COMMON_DEVICE_STATUS, VIRTIO_STATUS_FAILED);
}

void virtio_transport_queue_make_available(virtqueue_t *queue, uint16_t descriptor_index) {
    queue->available->ring[queue->available->index % queue->size] = descriptor_index;
    dma_memory_barrier();
    queue->available->index = (uint16_t)(queue->available->index + 1);
}

void virtio_transport_queue_notify(virtqueue_t *queue) {
    dma_memory_barrier();
    *queue->notify_register = queue->queue_index;
}

int virtio_transport_queue_next_used(virtqueue_t *queue, uint32_t *descriptor_index, uint32_t *length) {
    if (!virtio_transport_queue_has_used(queue)) return 0;
    dma_memory_barrier();
    volatile virtqueue_used_element_t *element = &queue->used->ring[queue->last_used_index % queue->size];
    *descriptor_index = element->id;
    *length = element->length;
    queue->last_used_index++;
    return 1;
}
