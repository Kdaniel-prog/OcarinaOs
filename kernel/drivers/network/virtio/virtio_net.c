/* kernel/drivers/network/virtio/virtio_net.c — virtio-net over the shared modern virtio-pci transport, interrupt-driven receive queue (see docs/drivers/network.md). */
#include "drivers/network/network_driver.h"
#include "net/core/network_interface.h"
#include "hal/bus/virtio.h"
#include "mm/heap/heap.h"
#include "net/core/net.h"
#include "compatibility/linux/linux_uapi.h"
#include <stddef.h>

#define VIRTIO_NET_FEATURE_MAC             (1u << 5)
#define VIRTIO_NET_FEATURE_STATUS          (1u << 16)
#define VIRTIO_NET_FEATURE_CONTROL_QUEUE   (1u << 17)
#define VIRTIO_NET_FEATURE_CONTROL_MAC     (1u << 23)   /* VIRTIO_NET_F_CTRL_MAC_ADDR */
#define VIRTIO_NET_CONFIG_STATUS           6
#define VIRTIO_NET_STATUS_LINK_UP          1
#define VIRTIO_NET_QUEUE_SIZE              32
#define VIRTIO_NET_RECEIVE_QUEUE           0
#define VIRTIO_NET_TRANSMIT_QUEUE          1
#define VIRTIO_NET_CONTROL_QUEUE           2    /* without VIRTIO_NET_F_MQ */
#define VIRTIO_NET_CONTROL_QUEUE_SIZE      2    /* one command: the readable header with the MAC, the writable ack */
#define VIRTIO_NET_CONTROL_MAC             1    /* VIRTIO_NET_CTRL_MAC */
#define VIRTIO_NET_CONTROL_MAC_ADDRESS_SET 1    /* VIRTIO_NET_CTRL_MAC_ADDR_SET */
#define VIRTIO_NET_CONTROL_COMMAND_LENGTH  8    /* struct virtio_net_ctrl_hdr (class, command) and the 6-byte MAC */
#define VIRTIO_NET_CONTROL_ACK_OFFSET      16
#define VIRTIO_NET_HEADER_LENGTH           12   /* struct virtio_net_hdr with num_buffers, always present with VERSION_1 */

typedef struct {
    const pci_device_t *pci_device;
    virtio_device_t transport;
    dma_buffer_t    receive_memory;
    dma_buffer_t    transmit_memory;
    int             has_link_status;
    int             has_control_queue;
    int             control_busy;       /* a command is with the device; its used element has not come back yet */
    virtqueue_t     control_queue;
    dma_buffer_t    control_memory;
    virtqueue_t     receive_queue;
    virtqueue_t     transmit_queue;
    uint8_t        *receive_buffers;
    uint8_t        *transmit_buffers;
    uint8_t         transmit_busy[VIRTIO_NET_QUEUE_SIZE];
    uint16_t        transmit_next;
} virtio_net_device_t;

static void virtio_net_reclaim_transmitted(virtio_net_device_t *device) {
    uint32_t descriptor_index, length;
    while (virtio_transport_queue_next_used(&device->transmit_queue, &descriptor_index, &length))
        if (descriptor_index < device->transmit_queue.size) device->transmit_busy[descriptor_index] = 0;
}

/* A full ring asks for a used-buffer interrupt, so the stack's transmit backlog moves on without polling. */
static int virtio_net_transmit_slot_free(virtio_net_device_t *device) {
    virtio_net_reclaim_transmitted(device);
    if (device->transmit_busy[device->transmit_next]) {
        virtio_transport_queue_allow_interrupts(&device->transmit_queue);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);   // the flag must be visible before the used ring is read again
        virtio_net_reclaim_transmitted(device);
        if (device->transmit_busy[device->transmit_next]) return 0;
    }
    virtio_transport_queue_suppress_interrupts(&device->transmit_queue);
    return 1;
}

static int virtio_net_send(network_interface_t *interface, const uint8_t *frame, uint16_t length) {
    virtio_net_device_t *device = interface->driver_context;
    virtqueue_t *queue = &device->transmit_queue;
    if (!virtio_net_transmit_slot_free(device)) return -1;
    uint16_t descriptor_index = device->transmit_next;
    uint8_t *buffer = device->transmit_buffers + (uint32_t)descriptor_index * NETWORK_BUFFER_SIZE;
    for (int offset = 0; offset < VIRTIO_NET_HEADER_LENGTH; offset++) buffer[offset] = 0;
    queue->descriptors[descriptor_index].length = VIRTIO_NET_HEADER_LENGTH + network_copy_frame(buffer + VIRTIO_NET_HEADER_LENGTH, frame, length);
    device->transmit_busy[descriptor_index] = 1;
    device->transmit_next = (uint16_t)((descriptor_index + 1) % queue->size);
    virtio_transport_queue_make_available(queue, descriptor_index);
    virtio_transport_queue_notify(queue);
    return 0;
}

static int virtio_net_poll(network_interface_t *interface, int budget) {
    virtio_net_device_t *device = interface->driver_context;
    virtqueue_t *queue = &device->receive_queue;
    uint32_t descriptor_index, length;
    int handled = 0;
    while (handled < budget && virtio_transport_queue_next_used(queue, &descriptor_index, &length)) {
        if (descriptor_index >= queue->size) continue;
        if (length > VIRTIO_NET_HEADER_LENGTH && length <= NETWORK_BUFFER_SIZE)
            network_interface_receive(interface, device->receive_buffers + descriptor_index * NETWORK_BUFFER_SIZE + VIRTIO_NET_HEADER_LENGTH,
                                      (uint16_t)(length - VIRTIO_NET_HEADER_LENGTH));
        virtio_transport_queue_make_available(queue, (uint16_t)descriptor_index);
        handled++;
    }
    if (handled) virtio_transport_queue_notify(queue);
    return handled;
}

static void virtio_net_read_link(network_interface_t *interface, network_link_t *link) {
    virtio_net_device_t *device = interface->driver_context;
    link->up = !device->has_link_status ||
               (mmio_read16(device->transport.device_configuration, VIRTIO_NET_CONFIG_STATUS) & VIRTIO_NET_STATUS_LINK_UP);
    link->full_duplex = 1;
    link->speed_megabits_per_second = 0;
}

/* Virtio 5.1.6.5.2 VIRTIO_NET_CTRL_MAC_ADDR_SET, not waited for (no busy-wait): see docs/drivers/network.md. */
static int virtio_net_set_mac_address(network_interface_t *interface, const uint8_t mac_address[MAC_ADDRESS_LENGTH]) {
    virtio_net_device_t *device = interface->driver_context;
    if (!device->has_control_queue) return -EOPNOTSUPP;   // Linux virtnet_set_mac_address on a VERSION_1 device without the feature
    uint32_t descriptor_index, length;
    while (virtio_transport_queue_next_used(&device->control_queue, &descriptor_index, &length)) device->control_busy = 0;
    if (device->control_busy) return -EBUSY;
    uint8_t *command = device->control_memory.virtual_address;
    command[0] = VIRTIO_NET_CONTROL_MAC;
    command[1] = VIRTIO_NET_CONTROL_MAC_ADDRESS_SET;
    for (int byte_index = 0; byte_index < MAC_ADDRESS_LENGTH; byte_index++) command[2 + byte_index] = mac_address[byte_index];
    volatile virtqueue_descriptor_t *descriptors = device->control_queue.descriptors;
    descriptors[0].address = device->control_memory.physical_address;
    descriptors[0].length = VIRTIO_NET_CONTROL_COMMAND_LENGTH;
    descriptors[0].flags = VIRTQUEUE_DESCRIPTOR_NEXT;
    descriptors[0].next = 1;
    descriptors[1].address = device->control_memory.physical_address + VIRTIO_NET_CONTROL_ACK_OFFSET;
    descriptors[1].length = 1;
    descriptors[1].flags = VIRTQUEUE_DESCRIPTOR_WRITE;
    device->control_busy = 1;
    virtio_transport_queue_make_available(&device->control_queue, 0);
    virtio_transport_queue_notify(&device->control_queue);
    return 0;
}

static const network_driver_operations_t virtio_net_operations = {
    .send = virtio_net_send, .poll = virtio_net_poll, .read_link = virtio_net_read_link, .set_mac_address = virtio_net_set_mac_address,
};

/* Points every descriptor of a queue at its own 2 KB buffer; receive buffers are device-writable. */
static int virtio_net_attach_buffers(virtqueue_t *queue, dma_buffer_t *memory, uint8_t **buffers, uint16_t descriptor_flags) {
    if (!network_dma_allocate((uint64_t)queue->size * NETWORK_BUFFER_SIZE, DMA_LIMIT_64_BIT, memory)) return 0;
    *buffers = memory->virtual_address;
    for (uint16_t index = 0; index < queue->size; index++) {
        queue->descriptors[index].address = memory->physical_address + (uint64_t)index * NETWORK_BUFFER_SIZE;
        queue->descriptors[index].length = NETWORK_BUFFER_SIZE;
        queue->descriptors[index].flags = descriptor_flags;
    }
    return 1;
}

static void virtio_net_interrupt(void *context) {
    (void)context;
    network_request_service();
}

static int virtio_net_setup_control_queue(virtio_net_device_t *device) {
    if (!virtio_transport_setup_queue(&device->transport, VIRTIO_NET_CONTROL_QUEUE, VIRTIO_NET_CONTROL_QUEUE_SIZE, &device->control_queue) ||
        !network_dma_allocate(NETWORK_BUFFER_SIZE, DMA_LIMIT_64_BIT, &device->control_memory))
        return 0;
    virtio_transport_queue_suppress_interrupts(&device->control_queue);
    device->has_control_queue = 1;
    return 1;
}

/* Every receive buffer posted, the transmit ring empty, then DRIVER_OK. */
static void virtio_net_start_queues(virtio_net_device_t *device) {
    virtio_transport_queue_suppress_interrupts(&device->transmit_queue);
    for (uint16_t index = 0; index < device->transmit_queue.size; index++) device->transmit_busy[index] = 0;
    device->transmit_next = 0;
    device->control_busy = 0;
    for (uint16_t index = 0; index < device->receive_queue.size; index++) virtio_transport_queue_make_available(&device->receive_queue, index);
    virtio_transport_set_driver_ok(&device->transport);
    virtio_transport_queue_notify(&device->receive_queue);
}

static int virtio_net_setup(virtio_net_device_t *device) {
    int64_t features = virtio_transport_negotiate(&device->transport, VIRTIO_NET_FEATURE_MAC | VIRTIO_NET_FEATURE_STATUS |
                                                  VIRTIO_NET_FEATURE_CONTROL_QUEUE | VIRTIO_NET_FEATURE_CONTROL_MAC);
    if (features < 0 || !(features & VIRTIO_NET_FEATURE_MAC)) return 0;
    device->has_link_status = (features & VIRTIO_NET_FEATURE_STATUS) != 0;
    uint32_t control = VIRTIO_NET_FEATURE_CONTROL_QUEUE | VIRTIO_NET_FEATURE_CONTROL_MAC;
    if ((features & control) == control && !virtio_net_setup_control_queue(device)) return 0;
    if (!virtio_transport_attach_interrupt(device->pci_device, &device->transport, virtio_net_interrupt, device) ||
        !virtio_transport_setup_queue(&device->transport, VIRTIO_NET_RECEIVE_QUEUE, VIRTIO_NET_QUEUE_SIZE, &device->receive_queue) ||
        !virtio_transport_setup_queue(&device->transport, VIRTIO_NET_TRANSMIT_QUEUE, VIRTIO_NET_QUEUE_SIZE, &device->transmit_queue) ||
        !virtio_net_attach_buffers(&device->receive_queue, &device->receive_memory, &device->receive_buffers, VIRTQUEUE_DESCRIPTOR_WRITE) ||
        !virtio_net_attach_buffers(&device->transmit_queue, &device->transmit_memory, &device->transmit_buffers, 0))
        return 0;
    virtio_net_start_queues(device);
    return 1;
}

static void virtio_net_release(virtio_net_device_t *device) {
    virtio_transport_release(device->pci_device, &device->transport);
    uint64_t receive_size = (uint64_t)device->receive_queue.size * NETWORK_BUFFER_SIZE;
    uint64_t transmit_size = (uint64_t)device->transmit_queue.size * NETWORK_BUFFER_SIZE;
    if (device->receive_memory.physical_address) network_dma_free(&device->receive_memory, receive_size);
    if (device->transmit_memory.physical_address) network_dma_free(&device->transmit_memory, transmit_size);
    if (device->control_memory.physical_address) network_dma_free(&device->control_memory, NETWORK_BUFFER_SIZE);
    virtio_transport_free_queue(&device->control_queue);
    virtio_transport_free_queue(&device->receive_queue);
    virtio_transport_free_queue(&device->transmit_queue);
    kfree(device);
}

static int virtio_net_attach(device_t *virtio_device, const pci_device_t *pci_device) {
    virtio_net_device_t *device = kmalloc(sizeof(virtio_net_device_t));
    if (!device) { network_driver_report_failure("virtio-net", "out of memory"); return -ENOMEM; }
    for (size_t offset = 0; offset < sizeof(virtio_net_device_t); offset++) ((uint8_t *)device)[offset] = 0;
    device->pci_device = pci_device;
    if (!virtio_transport_map_regions(pci_device, &device->transport)) {
        network_driver_report_failure("virtio-net", "no modern virtio-pci capabilities");
        kfree(device);
        return -ENODEV;
    }
    pci_enable(pci_device, PCI_COMMAND_MEMORY_SPACE | PCI_COMMAND_BUS_MASTER);
    if (!virtio_net_setup(device)) {
        network_driver_report_failure("virtio-net", "device setup failed");
        virtio_net_release(device);
        return -EIO;
    }
    uint8_t mac_address[MAC_ADDRESS_LENGTH];
    for (int byte_index = 0; byte_index < MAC_ADDRESS_LENGTH; byte_index++)
        mac_address[byte_index] = mmio_read8(device->transport.device_configuration, (uint32_t)byte_index);
    network_interface_t *interface = network_interface_register("virtio-net", mac_address, &virtio_net_operations, device);
    if (!interface) { virtio_net_release(device); return -ENOMEM; }
    interface->interrupt_driven = 1;
    virtio_device->driver_data = device;
    return 0;
}

static int virtio_net_probe(device_t *device) {
    return virtio_net_attach(device, virtio_pci_device_of(device));
}

/* A reset device ignores the queues; frames sent meanwhile are lost like on a link that went down. */
static int virtio_net_suspend(device_t *device) {
    virtio_net_device_t *network = device->driver_data;
    return virtio_transport_reset(&network->transport) ? 0 : -EIO;
}

static int virtio_net_resume(device_t *device) {
    virtio_net_device_t *network = device->driver_data;
    virtio_device_t *transport = &network->transport;
    if (!virtio_transport_restore(transport) ||
        (network->has_control_queue && !virtio_transport_restore_queue(transport, &network->control_queue)) ||
        !virtio_transport_restore_queue(transport, &network->receive_queue) ||
        !virtio_transport_restore_queue(transport, &network->transmit_queue))
        return -EIO;
    if (network->has_control_queue) virtio_transport_queue_suppress_interrupts(&network->control_queue);
    virtio_net_start_queues(network);
    return 0;
}

static const device_power_operations_t virtio_net_power = { .suspend = virtio_net_suspend, .resume = virtio_net_resume };

static const virtio_device_id_t virtio_net_identifiers[] = { VIRTIO_ID_NET, 0 };
static device_driver_t virtio_net_driver = {
    .name = "virtio_net", .bus = &virtio_bus_type, .identifiers = virtio_net_identifiers, .probe = virtio_net_probe,
    .power = &virtio_net_power,
};

void virtio_net_driver_register(void) { driver_register(&virtio_net_driver); }
