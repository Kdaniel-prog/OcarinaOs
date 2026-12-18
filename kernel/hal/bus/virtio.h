/* kernel/hal/bus/virtio.h — modern virtio-pci transport (virtio 1.x) and split virtqueues, shared by the virtio drivers. */
#pragma once
#include <stdint.h>
#include "pci.h"
#include "mm/physical/dma.h"

#define VIRTIO_PCI_VENDOR           0x1AF4

/* Virtio device IDs (virtio 1.2 section 5) that OcarinaOs drives; the virtio bus matches drivers on them. */
#define VIRTIO_ID_NET     1
#define VIRTIO_ID_BLOCK   2
#define VIRTIO_ID_GPU     16
#define VIRTIO_ID_SOUND   25

/* Common configuration registers (virtio 1.2 section 4.1.4.3) used outside the transport too. */
#define VIRTIO_COMMON_DEVICE_FEATURE_SELECT 0x00
#define VIRTIO_COMMON_DEVICE_STATUS         0x14
#define VIRTIO_STATUS_ACKNOWLEDGE           1

/* A virtio driver's ID table: virtio device IDs ending with 0. */
typedef uint32_t virtio_device_id_t;

extern bus_type_t virtio_bus_type;

/* Registers the virtio bus and the virtio-pci driver, which adds a virtioN device below each virtio PCI function. */
void virtio_bus_initialize(void);
/* Physical address of the function's common configuration, without mapping it or probing BAR sizes; 0 when absent. */
uint64_t virtio_pci_common_configuration_address(const pci_device_t *pci_device);
/* The PCI function behind a virtioN device. */
static inline const pci_device_t *virtio_pci_device_of(const device_t *device) { return pci_device_of(device->parent); }
#define VIRTQUEUE_DESCRIPTOR_NEXT   1
#define VIRTQUEUE_DESCRIPTOR_WRITE  2
#define VIRTQUEUE_DESCRIPTOR_INDIRECT 4   /* the buffer is a table of descriptors (VIRTIO_RING_F_INDIRECT_DESC) */

typedef struct {
    volatile uint8_t    *common;
    volatile uint8_t    *notify_base;
    uint32_t             notify_multiplier;
    volatile uint8_t    *device_configuration;
    volatile uint8_t    *isr_status;          /* read-to-clear interrupt cause, needed only on a shared INTx line */
    pci_interrupt_mode_t interrupt_mode;
    interrupt_handler_t  interrupt_handler;
    void                *interrupt_context;
    interrupt_handler_t  configuration_handler;   /* device configuration changed, NULL = not watched */
    void                *configuration_context;
    int16_t              configuration_vector;    /* its own MSI-X vector + 1, 0 = none */
    uint32_t             features;                /* feature word 0 as negotiated, offered again on resume */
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
    uint64_t                         memory_physical_address;
    uint64_t                         memory_page_count;
} virtqueue_t;

#define VIRTQUEUE_AVAILABLE_NO_INTERRUPT 1

/* Finds and maps the common, notify, ISR and device configuration regions; returns 0 for legacy-only devices. */
int  virtio_transport_map_regions(const pci_device_t *pci_device, virtio_device_t *device);
/* Reset + status handshake (virtio 1.2 section 3.1.1); VERSION_1 is required. Returns the accepted feature word 0, or -1. */
int64_t virtio_transport_negotiate(virtio_device_t *device, uint32_t wanted_features);
/* Call after negotiation and before the queues: MSI-X entry 0 serves every queue, INTx is checked through the ISR. */
int  virtio_transport_attach_interrupt(const pci_device_t *pci_device, virtio_device_t *device,
                                       interrupt_handler_t handler, void *context);
/* After virtio_transport_attach_interrupt: configuration changes call handler, through MSI-X entry 1 or the INTx ISR bit. */
int  virtio_transport_attach_configuration_interrupt(const pci_device_t *pci_device, virtio_device_t *device,
                                                     interrupt_handler_t handler, void *context);
/* Sets up queue_index with at most maximum_size entries; every used buffer raises the attached interrupt. */
int  virtio_transport_setup_queue(virtio_device_t *device, uint16_t queue_index, uint16_t maximum_size, virtqueue_t *queue);
void virtio_transport_set_driver_ok(virtio_device_t *device);
/* Resume after a reset: the probe's features, then each queue empty on its old rings; 1 on success (docs/drivers/sleep.md). */
int  virtio_transport_restore(virtio_device_t *device);
int  virtio_transport_restore_queue(virtio_device_t *device, virtqueue_t *queue);
/* Sleeps until a reset completes; returns 0 if the device never reads back status 0 (it may still use its queues and buffers). */
int  virtio_transport_reset(virtio_device_t *device);
void virtio_transport_set_failed(virtio_device_t *device);
/* Error and removal paths: marks the device failed and gives back its interrupt; queues are freed one by one (after the device stopped). */
void virtio_transport_release(const pci_device_t *pci_device, virtio_device_t *device);
void virtio_transport_free_queue(virtqueue_t *queue);
/* For queues whose completions the driver collects lazily (transmit rings). */
static inline void virtio_transport_queue_suppress_interrupts(virtqueue_t *queue) { queue->available->flags = VIRTQUEUE_AVAILABLE_NO_INTERRUPT; }
static inline void virtio_transport_queue_allow_interrupts(virtqueue_t *queue) { queue->available->flags = 0; }

void virtio_transport_queue_make_available(virtqueue_t *queue, uint16_t descriptor_index);
void virtio_transport_queue_notify(virtqueue_t *queue);
static inline int virtio_transport_queue_has_used(const virtqueue_t *queue) { return queue->used->index != queue->last_used_index; }
/* Consumes one used element; returns 0 when the device has not completed anything new. */
int  virtio_transport_queue_next_used(virtqueue_t *queue, uint32_t *descriptor_index, uint32_t *length);
