/* hal/bus/virtio.h — modern virtio-pci transport (virtio 1.x) and split virtqueues, shared by the virtio drivers. */
#pragma once
#include <stdint.h>
#include "bus/pci.h"
#include "mm/dma.h"

#define VIRTIO_PCI_VENDOR           0x1AF4
#define VIRTQUEUE_DESCRIPTOR_NEXT   1
#define VIRTQUEUE_DESCRIPTOR_WRITE  2

typedef struct {
    volatile uint8_t *common;
    volatile uint8_t *notify_base;
    uint32_t          notify_multiplier;
    volatile uint8_t *device_configuration;
} virtio_device_t;

typedef struct {
    uint64_t address;
    uint32_t length;
    uint16_t flags;
    uint16_t next;
} virtqueue_descriptor_t;

typedef struct {
    uint16_t flags;
    uint16_t index;
    uint16_t ring[];
} virtqueue_available_t;

typedef struct {
    uint32_t id;
    uint32_t length;
} virtqueue_used_element_t;

typedef struct {
    uint16_t                 flags;
    uint16_t                 index;
    virtqueue_used_element_t ring[];
} virtqueue_used_t;

typedef struct {
    volatile virtqueue_descriptor_t *descriptors;
    volatile virtqueue_available_t  *available;
    volatile virtqueue_used_t       *used;
    volatile uint16_t               *notify_register;
    uint16_t                         size;
    uint16_t                         queue_index;
    uint16_t                         last_used_index;
} virtqueue_t;

/* Finds and maps the common, notify and device configuration regions; returns 0 for legacy-only devices. */
int  virtio_transport_map_regions(const pci_device_t *pci_device, virtio_device_t *device);
/* Reset + status handshake (virtio 1.2 section 3.1.1); VERSION_1 is required. Returns the accepted feature word 0, or -1. */
int64_t virtio_transport_negotiate(virtio_device_t *device, uint32_t wanted_features);
/* Sets up queue_index with at most maximum_size entries, interrupts suppressed (polled drivers). */
int  virtio_transport_setup_queue(virtio_device_t *device, uint16_t queue_index, uint16_t maximum_size, virtqueue_t *queue);
void virtio_transport_set_driver_ok(virtio_device_t *device);
void virtio_transport_set_failed(virtio_device_t *device);

void virtio_transport_queue_make_available(virtqueue_t *queue, uint16_t descriptor_index);
void virtio_transport_queue_notify(virtqueue_t *queue);
static inline int virtio_transport_queue_has_used(const virtqueue_t *queue) { return queue->used->index != queue->last_used_index; }
/* Consumes one used element; returns 0 when the device has not completed anything new. */
int  virtio_transport_queue_next_used(virtqueue_t *queue, uint32_t *descriptor_index, uint32_t *length);
