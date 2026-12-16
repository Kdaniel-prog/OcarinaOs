/* kernel/drivers/usb/xhci.h — xHCI USB host controller driver: rings, slots, ports, transfers (see docs/drivers/usb.md). */
#pragma once
#include "mm/dma.h"
#include <stdint.h>

/* Port speed IDs as reported in PORTSC (default protocol speed IDs). */
#define XHCI_SPEED_FULL   1
#define XHCI_SPEED_LOW    2
#define XHCI_SPEED_HIGH   3
#define XHCI_SPEED_SUPER  4

#define XHCI_COMPLETION_SUCCESS       1
#define XHCI_COMPLETION_SHORT_PACKET  13
#define XHCI_TRANSFER_STUCK           (-2)   /* a timed-out transfer could not be stopped: the device may still use the buffer */

typedef struct xhci_controller xhci_controller_t;

/* Runs from event processing: it must not wait, only record state or submit the next transfer. */
typedef void (*xhci_transfer_callback_t)(void *context, uint8_t completion_code, uint32_t transferred_length);

typedef struct {
    uint8_t  root_port;            /* 1-based root hub port the device tree hangs off */
    uint8_t  speed;
    uint32_t route_string;         /* 4 bits per hub tier below the root port */
    uint8_t  transaction_translator_slot;   /* high-speed hub slot for low/full-speed devices, else 0 */
    uint8_t  transaction_translator_port;
    uint8_t  multiple_transaction_translators;
} xhci_device_location_t;

int  xhci_initialize(void);
/* The controller's PCI device and its USB bus number (1 for the first controller). */
struct device;
struct device *xhci_controller_device(const xhci_controller_t *controller);
int  xhci_controller_number(const xhci_controller_t *controller);
int  xhci_controller_count(void);
xhci_controller_t *xhci_controller_at(int index);
void xhci_process_all_events(void);

/* Root hub ports (1-based). */
int     xhci_next_port_change(xhci_controller_t *controller);
int     xhci_port_connected(xhci_controller_t *controller, uint8_t port);
int     xhci_port_reset(xhci_controller_t *controller, uint8_t port);
uint8_t xhci_port_speed(xhci_controller_t *controller, uint8_t port);

/* Device slots. */
uint8_t xhci_device_create(xhci_controller_t *controller, const xhci_device_location_t *location, uint16_t max_packet_size);
void    xhci_device_destroy(xhci_controller_t *controller, uint8_t slot_id);
int     xhci_control_endpoint_update(xhci_controller_t *controller, uint8_t slot_id, uint16_t max_packet_size);
int     xhci_device_mark_hub(xhci_controller_t *controller, uint8_t slot_id, uint8_t port_count,
                             uint8_t multiple_transaction_translators, uint8_t think_time);
int     xhci_endpoint_configure(xhci_controller_t *controller, uint8_t slot_id, uint8_t endpoint_address,
                                uint8_t attributes, uint16_t max_packet_size, uint8_t interval);

/* Transfers: buffers are physical DMA addresses. Synchronous calls return transferred bytes or -1. */
int xhci_control_transfer(xhci_controller_t *controller, uint8_t slot_id, uint8_t request_type, uint8_t request,
                          uint16_t value, uint16_t index, uint64_t buffer_physical, uint16_t length);
int xhci_transfer_submit(xhci_controller_t *controller, uint8_t slot_id, uint8_t endpoint_address,
                         uint64_t buffer_physical, uint32_t length, xhci_transfer_callback_t callback, void *context);
int xhci_transfer_wait(xhci_controller_t *controller, uint8_t slot_id, uint8_t endpoint_address,
                       uint64_t buffer_physical, uint32_t length);
/* Clears a halt after a failed asynchronous transfer; it waits, so never call it from a transfer callback. */
int xhci_endpoint_recover(xhci_controller_t *controller, uint8_t slot_id, uint8_t endpoint_address);

/* Waits for *flag to become non-zero while processing events; returns 0, or -1 after timeout_ticks (100 Hz). */
int xhci_wait_for_flag(volatile int *flag, uint64_t timeout_ticks);
void xhci_sleep_ticks(uint64_t ticks);
/* USB thread: sleeps until an xHCI interrupt arrives or some waiter processed events. */
void xhci_wait_for_work(void);

/* Zeroed, physically contiguous DMA pages for rings and transfer buffers, within the controller's DMA limit (AC64). */
void *xhci_dma_allocate(const xhci_controller_t *controller, uint64_t page_count, uint64_t *physical_out);
