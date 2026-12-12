/* hal/net/virtio_net.c — virtio-net over the modern virtio-pci transport, split virtqueues, polled (see docs/drivers/network.md). */
#include "network_driver.h"
#include "network_interface.h"
#include "../../kernel/mm/heap.h"
#include "../../kernel/mm/vmm.h"
#include <stddef.h>

#define VIRTIO_NET_TRANSITIONAL_DEVICE_ID  0x1000
#define VIRTIO_NET_MODERN_DEVICE_ID        0x1041

#define VIRTIO_PCI_CAPABILITY_COMMON       1
#define VIRTIO_PCI_CAPABILITY_NOTIFY       2
#define VIRTIO_PCI_CAPABILITY_DEVICE       4
#define VIRTIO_CAPABILITY_TYPE_OFFSET      3
#define VIRTIO_CAPABILITY_BAR_OFFSET       4
#define VIRTIO_CAPABILITY_REGION_OFFSET    8
#define VIRTIO_CAPABILITY_LENGTH_OFFSET    12
#define VIRTIO_CAPABILITY_MULTIPLIER_OFFSET 16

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

#define VIRTIO_STATUS_ACKNOWLEDGE  1
#define VIRTIO_STATUS_DRIVER       2
#define VIRTIO_STATUS_DRIVER_OK    4
#define VIRTIO_STATUS_FEATURES_OK  8
#define VIRTIO_STATUS_FAILED       128

#define VIRTIO_NET_FEATURE_MAC      (1u << 5)
#define VIRTIO_NET_FEATURE_STATUS   (1u << 16)
#define VIRTIO_FEATURE_VERSION_1    (1u << 0)   /* bit 32, in feature word 1 */
#define VIRTIO_NET_STATUS_LINK_UP   1
#define VIRTIO_NET_CONFIG_STATUS    6
#define VIRTIO_MSIX_NO_VECTOR       0xFFFF

#define VIRTQ_DESCRIPTOR_WRITE      2
#define VIRTQ_AVAIL_NO_INTERRUPT    1
#define VIRTIO_NET_QUEUE_SIZE       32
#define VIRTIO_NET_RECEIVE_QUEUE    0
#define VIRTIO_NET_TRANSMIT_QUEUE   1
#define VIRTIO_NET_HEADER_LENGTH    12   /* struct virtio_net_hdr with num_buffers, always present with VERSION_1 */
#define VIRTIO_RESET_TIMEOUT_MICROSECONDS 100000
#define PAGE_SIZE                   4096

typedef struct __attribute__((packed)) {
    uint64_t address;
    uint32_t length;
    uint16_t flags;
    uint16_t next;
} virtq_descriptor_t;

typedef struct __attribute__((packed)) {
    uint16_t flags;
    uint16_t index;
    uint16_t ring[VIRTIO_NET_QUEUE_SIZE];
} virtq_available_t;

typedef struct __attribute__((packed)) {
    uint32_t id;
    uint32_t length;
} virtq_used_element_t;

typedef struct __attribute__((packed)) {
    uint16_t flags;
    uint16_t index;
    virtq_used_element_t ring[VIRTIO_NET_QUEUE_SIZE];
} virtq_used_t;

typedef struct {
    volatile virtq_descriptor_t *descriptors;
    volatile virtq_available_t  *available;
    volatile virtq_used_t       *used;
    uint8_t           *buffers;
    uint16_t           size;
    uint16_t           last_used_index;
    volatile uint16_t *notify_register;
    uint16_t           queue_index;
} virtqueue_t;

typedef struct {
    volatile uint8_t *common;
    volatile uint8_t *notify_base;
    uint32_t          notify_multiplier;
    volatile uint8_t *device_config;
    int               has_link_status;
    virtqueue_t       receive_queue;
    virtqueue_t       transmit_queue;
    uint8_t           transmit_busy[VIRTIO_NET_QUEUE_SIZE];
    uint16_t          transmit_next;
} virtio_net_device_t;

static volatile uint8_t *virtio_map_capability(const pci_device_t *pci_device, uint8_t capability) {
    pci_bar_t bar;
    uint8_t bar_index = pci_configuration_read8(pci_device, (uint8_t)(capability + VIRTIO_CAPABILITY_BAR_OFFSET));
    if (bar_index > 5 || !pci_read_bar(pci_device, bar_index, &bar) || bar.is_io_space) return NULL;
    uint32_t offset = pci_configuration_read32(pci_device, (uint8_t)(capability + VIRTIO_CAPABILITY_REGION_OFFSET));
    uint32_t length = pci_configuration_read32(pci_device, (uint8_t)(capability + VIRTIO_CAPABILITY_LENGTH_OFFSET));
    return (volatile uint8_t *)vmm_map_mmio(bar.address + offset, length);
}

static int virtio_find_capabilities(const pci_device_t *pci_device, virtio_net_device_t *device) {
    for (uint8_t capability = pci_find_capability(pci_device, PCI_CAPABILITY_VENDOR, 0); capability;
         capability = pci_find_capability(pci_device, PCI_CAPABILITY_VENDOR, capability)) {
        uint8_t type = pci_configuration_read8(pci_device, (uint8_t)(capability + VIRTIO_CAPABILITY_TYPE_OFFSET));
        if (type == VIRTIO_PCI_CAPABILITY_COMMON && !device->common) {
            device->common = virtio_map_capability(pci_device, capability);
        } else if (type == VIRTIO_PCI_CAPABILITY_NOTIFY && !device->notify_base) {
            device->notify_base = virtio_map_capability(pci_device, capability);
            device->notify_multiplier = pci_configuration_read32(pci_device, (uint8_t)(capability + VIRTIO_CAPABILITY_MULTIPLIER_OFFSET));
        } else if (type == VIRTIO_PCI_CAPABILITY_DEVICE && !device->device_config) {
            device->device_config = virtio_map_capability(pci_device, capability);
        }
    }
    return device->common && device->notify_base && device->device_config;
}

static void virtio_set_status(virtio_net_device_t *device, uint8_t status) {
    mmio_write8(device->common, VIRTIO_COMMON_DEVICE_STATUS, status);
}

static uint32_t virtio_device_features(virtio_net_device_t *device, uint32_t word) {
    mmio_write32(device->common, VIRTIO_COMMON_DEVICE_FEATURE_SELECT, word);
    return mmio_read32(device->common, VIRTIO_COMMON_DEVICE_FEATURE);
}

static void virtio_driver_features(virtio_net_device_t *device, uint32_t word, uint32_t features) {
    mmio_write32(device->common, VIRTIO_COMMON_DRIVER_FEATURE_SELECT, word);
    mmio_write32(device->common, VIRTIO_COMMON_DRIVER_FEATURE, features);
}

static void virtio_write_address(virtio_net_device_t *device, uint32_t offset, uint64_t physical_address) {
    mmio_write32(device->common, offset, (uint32_t)physical_address);
    mmio_write32(device->common, offset + 4, (uint32_t)(physical_address >> 32));
}

/* One DMA block per queue: descriptor table, available ring, used ring on its own page, then one buffer per descriptor. */
static int virtio_setup_queue(virtio_net_device_t *device, virtqueue_t *queue, uint16_t queue_index) {
    mmio_write16(device->common, VIRTIO_COMMON_QUEUE_SELECT, queue_index);
    uint16_t device_size = mmio_read16(device->common, VIRTIO_COMMON_QUEUE_SIZE);
    if (device_size < VIRTIO_NET_QUEUE_SIZE) return 0;
    network_dma_buffer_t memory;
    uint64_t buffers_offset = 2 * PAGE_SIZE;
    if (!network_dma_allocate(buffers_offset + VIRTIO_NET_QUEUE_SIZE * NETWORK_BUFFER_SIZE, NETWORK_DMA_ANY_ADDRESS, &memory)) return 0;

    queue->descriptors = (volatile virtq_descriptor_t *)memory.virtual_address;
    queue->available = (volatile virtq_available_t *)(memory.virtual_address + VIRTIO_NET_QUEUE_SIZE * sizeof(virtq_descriptor_t));
    queue->used = (volatile virtq_used_t *)(memory.virtual_address + PAGE_SIZE);
    queue->buffers = memory.virtual_address + buffers_offset;
    queue->size = VIRTIO_NET_QUEUE_SIZE;
    queue->last_used_index = 0;
    queue->queue_index = queue_index;
    queue->available->flags = VIRTQ_AVAIL_NO_INTERRUPT;
    for (uint16_t index = 0; index < VIRTIO_NET_QUEUE_SIZE; index++)
        queue->descriptors[index].address = memory.physical_address + buffers_offset + (uint64_t)index * NETWORK_BUFFER_SIZE;

    uint16_t notify_offset = mmio_read16(device->common, VIRTIO_COMMON_QUEUE_NOTIFY_OFFSET);
    queue->notify_register = (volatile uint16_t *)(device->notify_base + (uint32_t)notify_offset * device->notify_multiplier);
    mmio_write16(device->common, VIRTIO_COMMON_QUEUE_SIZE, VIRTIO_NET_QUEUE_SIZE);
    mmio_write16(device->common, VIRTIO_COMMON_QUEUE_MSIX_VECTOR, VIRTIO_MSIX_NO_VECTOR);
    virtio_write_address(device, VIRTIO_COMMON_QUEUE_DESCRIPTOR, memory.physical_address);
    virtio_write_address(device, VIRTIO_COMMON_QUEUE_DRIVER, memory.physical_address + VIRTIO_NET_QUEUE_SIZE * sizeof(virtq_descriptor_t));
    virtio_write_address(device, VIRTIO_COMMON_QUEUE_DEVICE, memory.physical_address + PAGE_SIZE);
    mmio_write16(device->common, VIRTIO_COMMON_QUEUE_ENABLE, 1);
    return 1;
}

static void virtqueue_make_available(virtqueue_t *queue, uint16_t descriptor_index) {
    queue->available->ring[queue->available->index % queue->size] = descriptor_index;
    network_memory_barrier();
    queue->available->index++;
}

static void virtqueue_notify(virtqueue_t *queue) {
    network_memory_barrier();
    *queue->notify_register = queue->queue_index;
}

static void virtio_net_fill_receive_queue(virtio_net_device_t *device) {
    virtqueue_t *queue = &device->receive_queue;
    for (uint16_t index = 0; index < queue->size; index++) {
        queue->descriptors[index].length = NETWORK_BUFFER_SIZE;
        queue->descriptors[index].flags = VIRTQ_DESCRIPTOR_WRITE;
        virtqueue_make_available(queue, index);
    }
}

static void virtio_net_reclaim_transmitted(virtio_net_device_t *device) {
    virtqueue_t *queue = &device->transmit_queue;
    while (queue->last_used_index != queue->used->index) {
        uint32_t descriptor_index = queue->used->ring[queue->last_used_index % queue->size].id;
        if (descriptor_index < queue->size) device->transmit_busy[descriptor_index] = 0;
        queue->last_used_index++;
    }
}

static int virtio_net_send(network_interface_t *interface, const uint8_t *frame, uint16_t length) {
    virtio_net_device_t *device = interface->driver_context;
    virtqueue_t *queue = &device->transmit_queue;
    virtio_net_reclaim_transmitted(device);
    uint16_t descriptor_index = device->transmit_next;
    if (device->transmit_busy[descriptor_index]) return -1;
    uint8_t *buffer = queue->buffers + (uint32_t)descriptor_index * NETWORK_BUFFER_SIZE;
    for (int offset = 0; offset < VIRTIO_NET_HEADER_LENGTH; offset++) buffer[offset] = 0;
    queue->descriptors[descriptor_index].length = VIRTIO_NET_HEADER_LENGTH + network_copy_frame(buffer + VIRTIO_NET_HEADER_LENGTH, frame, length);
    queue->descriptors[descriptor_index].flags = 0;
    device->transmit_busy[descriptor_index] = 1;
    device->transmit_next = (uint16_t)((descriptor_index + 1) % queue->size);
    virtqueue_make_available(queue, descriptor_index);
    virtqueue_notify(queue);
    return 0;
}

static int virtio_net_poll(network_interface_t *interface, int budget) {
    virtio_net_device_t *device = interface->driver_context;
    virtqueue_t *queue = &device->receive_queue;
    int handled = 0;
    while (handled < budget && queue->last_used_index != queue->used->index) {
        volatile virtq_used_element_t *element = &queue->used->ring[queue->last_used_index % queue->size];
        uint32_t descriptor_index = element->id;
        uint32_t length = element->length;
        queue->last_used_index++;
        if (descriptor_index >= queue->size) continue;
        if (length > VIRTIO_NET_HEADER_LENGTH && length <= NETWORK_BUFFER_SIZE)
            network_interface_receive(interface, queue->buffers + descriptor_index * NETWORK_BUFFER_SIZE + VIRTIO_NET_HEADER_LENGTH,
                                      (uint16_t)(length - VIRTIO_NET_HEADER_LENGTH));
        virtqueue_make_available(queue, (uint16_t)descriptor_index);
        handled++;
    }
    if (handled) virtqueue_notify(queue);
    return handled;
}

static void virtio_net_read_link(network_interface_t *interface, network_link_t *link) {
    virtio_net_device_t *device = interface->driver_context;
    link->up = !device->has_link_status || (mmio_read16(device->device_config, VIRTIO_NET_CONFIG_STATUS) & VIRTIO_NET_STATUS_LINK_UP);
    link->full_duplex = 1;
    link->speed_megabits_per_second = 0;
}

static const network_driver_operations_t virtio_net_operations = {
    .send = virtio_net_send, .poll = virtio_net_poll, .read_link = virtio_net_read_link,
};

static int virtio_net_negotiate(virtio_net_device_t *device) {
    virtio_set_status(device, 0);
    if (!network_wait_for_bits(device->common, VIRTIO_COMMON_DEVICE_STATUS, 0xFF, 0, VIRTIO_RESET_TIMEOUT_MICROSECONDS)) return 0;
    virtio_set_status(device, VIRTIO_STATUS_ACKNOWLEDGE);
    virtio_set_status(device, VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER);
    uint32_t offered_low = virtio_device_features(device, 0);
    uint32_t offered_high = virtio_device_features(device, 1);
    if (!(offered_high & VIRTIO_FEATURE_VERSION_1) || !(offered_low & VIRTIO_NET_FEATURE_MAC)) return 0;
    uint32_t wanted_low = offered_low & (VIRTIO_NET_FEATURE_MAC | VIRTIO_NET_FEATURE_STATUS);
    device->has_link_status = (wanted_low & VIRTIO_NET_FEATURE_STATUS) != 0;
    virtio_driver_features(device, 0, wanted_low);
    virtio_driver_features(device, 1, VIRTIO_FEATURE_VERSION_1);
    virtio_set_status(device, VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER | VIRTIO_STATUS_FEATURES_OK);
    return (mmio_read8(device->common, VIRTIO_COMMON_DEVICE_STATUS) & VIRTIO_STATUS_FEATURES_OK) != 0;
}

static void virtio_net_attach(const pci_device_t *pci_device) {
    virtio_net_device_t *device = kmalloc(sizeof(virtio_net_device_t));
    if (!device) { network_driver_report_failure("virtio-net", "out of memory"); return; }
    for (size_t offset = 0; offset < sizeof(virtio_net_device_t); offset++) ((uint8_t *)device)[offset] = 0;
    if (!virtio_find_capabilities(pci_device, device)) {
        network_driver_report_failure("virtio-net", "no modern virtio-pci capabilities");
        kfree(device);
        return;
    }
    pci_enable(pci_device, PCI_COMMAND_MEMORY_SPACE | PCI_COMMAND_BUS_MASTER);
    if (!virtio_net_negotiate(device) ||
        !virtio_setup_queue(device, &device->receive_queue, VIRTIO_NET_RECEIVE_QUEUE) ||
        !virtio_setup_queue(device, &device->transmit_queue, VIRTIO_NET_TRANSMIT_QUEUE)) {
        virtio_set_status(device, VIRTIO_STATUS_FAILED);
        network_driver_report_failure("virtio-net", "device setup failed");
        kfree(device);
        return;
    }
    virtio_net_fill_receive_queue(device);
    virtio_set_status(device, VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER | VIRTIO_STATUS_FEATURES_OK | VIRTIO_STATUS_DRIVER_OK);
    virtqueue_notify(&device->receive_queue);

    uint8_t mac_address[MAC_ADDRESS_LENGTH];
    for (int byte_index = 0; byte_index < MAC_ADDRESS_LENGTH; byte_index++) mac_address[byte_index] = mmio_read8(device->device_config, (uint32_t)byte_index);
    network_interface_register("virtio-net", mac_address, &virtio_net_operations, device);
}

void virtio_net_probe(void) {
    static const uint16_t device_ids[] = { VIRTIO_NET_TRANSITIONAL_DEVICE_ID, VIRTIO_NET_MODERN_DEVICE_ID };
    network_probe_devices(PCI_VENDOR_VIRTIO, device_ids, sizeof(device_ids) / sizeof(device_ids[0]), virtio_net_attach);
}
