/* kernel/drivers/usb/host/xhci.h — xHCI USB host controller driver: rings, slots, ports, transfers (see docs/drivers/usb.md). */
#pragma once
#include "mm/physical/dma.h"
#include "device/device.h"
#include <stdint.h>

/* Port speed IDs as reported in PORTSC (default protocol speed IDs). */
#define XHCI_SPEED_FULL   1
#define XHCI_SPEED_LOW    2
#define XHCI_SPEED_HIGH   3
#define XHCI_SPEED_SUPER  4

#define XHCI_COMPLETION_SUCCESS       1
#define XHCI_COMPLETION_SHORT_PACKET  13
#define XHCI_COMPLETION_RING_UNDERRUN 14     /* isochronous OUT ring ran empty */
#define XHCI_COMPLETION_RING_OVERRUN  15     /* isochronous IN ring ran empty */
#define XHCI_COMPLETION_DEVICE_GONE   19     /* Context State Error: reported to transfers cut off by a slot teardown */
#define XHCI_COMPLETION_MISSED_SERVICE 23    /* an isochronous TD missed its service interval */
#define XHCI_COMPLETION_STOPPED       26
#define XHCI_COMPLETION_STOPPED_LENGTH_INVALID 27
#define XHCI_COMPLETION_STOPPED_SHORT_PACKET 28
#define XHCI_COMPLETION_DEVICE_STUCK  0xFF   /* driver-defined: the slot did not stop, so its DMA memory must never be reused */
#define XHCI_TRANSFER_STUCK           (-2)   /* a timed-out transfer could not be stopped: the device may still use the buffer */

typedef struct xhci_controller xhci_controller_t;

/* Runs from event processing: it must not wait, only record state or submit the next transfer. */
typedef void (*xhci_transfer_callback_t)(void *context, uint8_t completion_code, uint32_t transferred_length);

/* Isochronous endpoints report every transfer event here (trb_physical 0 for ring and slot events); same rules as above. */
typedef void (*xhci_isochronous_handler_t)(void *context, uint64_t trb_physical, uint8_t completion_code, uint32_t residual);

typedef struct {
    xhci_controller_t *controller;
    uint8_t slot_id;
    uint8_t endpoint_address;
} xhci_endpoint_reference_t;

/* Endpoint descriptor fields plus the SuperSpeed companion values (xHCI 1.2 section 6.2.3). */
typedef struct {
    uint8_t  endpoint_address;
    uint8_t  attributes;
    uint8_t  interval;                /* bInterval */
    uint8_t  max_burst;               /* additional packets per burst */
    uint8_t  mult;                    /* SuperSpeed isochronous: additional bursts per service interval */
    uint16_t max_packet_size;         /* wMaxPacketSize bits 10:0 */
    uint32_t bytes_per_interval;      /* Max ESIT Payload: bytes per service interval of a periodic endpoint */
} xhci_endpoint_configuration_t;

typedef struct {
    uint8_t  root_port;            /* 1-based root hub port the device tree hangs off */
    uint8_t  speed;
    uint32_t route_string;         /* 4 bits per hub tier below the root port */
    uint8_t  transaction_translator_slot;   /* high-speed hub slot for low/full-speed devices, else 0 */
    uint8_t  transaction_translator_port;
    uint8_t  multiple_transaction_translators;
} xhci_device_location_t;

/* Every xHCI call takes the xHCI lock; callbacks run under it. Recursive, and dropped while its holder sleeps (docs/drivers/usb.md "Locking"). */
void xhci_lock_acquire(void);
void xhci_lock_release(void);

/* power: the USB core's suspend and resume for every controller. */
int  xhci_initialize(const device_power_operations_t *power);
/* The controller's PCI device and its USB bus number (1 for the first controller). */
struct device;
struct device *xhci_controller_device(const xhci_controller_t *controller);
int  xhci_controller_number(const xhci_controller_t *controller);
int  xhci_controller_count(void);
xhci_controller_t *xhci_controller_at(int index);
/* Halts the controller for system sleep; 0 or -1. */
int  xhci_controller_suspend(xhci_controller_t *controller);
/* 0: running with its state kept; 1: state lost, reinitialized without device slots; -1: failed. */
int  xhci_controller_resume(xhci_controller_t *controller);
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
int     xhci_endpoint_configure(xhci_controller_t *controller, uint8_t slot_id, const xhci_endpoint_configuration_t *configuration);
/* Removes the endpoint from the slot (Configure Endpoint with its drop flag) and frees its ring. */
int     xhci_endpoint_drop(const xhci_endpoint_reference_t *endpoint);
/* Bounded: 0 when stopped with its ring emptied, -1 when stopped but not reusable, XHCI_TRANSFER_STUCK when it may still run. */
int     xhci_endpoint_stop(const xhci_endpoint_reference_t *endpoint);

/* Isochronous TDs (docs/drivers/usb.md "Isochronous streams"): one TRB each, scheduled as soon as possible after the last. */
int      xhci_isochronous_attach(const xhci_endpoint_reference_t *endpoint, xhci_isochronous_handler_t handler, void *context);
/* Returns the TD's TRB address, which its transfer event reports, or 0. interrupt=0 sets Block Event Interrupt. */
uint64_t xhci_isochronous_queue(const xhci_endpoint_reference_t *endpoint, uint64_t buffer_physical, uint32_t length, int interrupt);

/* Transfers: buffers are physical DMA addresses. Synchronous calls return transferred bytes or -1. */
int xhci_control_transfer(xhci_controller_t *controller, uint8_t slot_id, uint8_t request_type, uint8_t request,
                          uint16_t value, uint16_t index, uint64_t buffer_physical, uint16_t length);
int xhci_transfer_submit(xhci_controller_t *controller, uint8_t slot_id, uint8_t endpoint_address,
                         uint64_t buffer_physical, uint32_t length, xhci_transfer_callback_t callback, void *context);
int xhci_transfer_wait(xhci_controller_t *controller, uint8_t slot_id, uint8_t endpoint_address,
                       uint64_t buffer_physical, uint32_t length);
/* Ends a pending asynchronous transfer (its callback may still run once with a stop code): 0, or XHCI_TRANSFER_STUCK when the buffer is lost. */
int xhci_transfer_cancel(const xhci_endpoint_reference_t *endpoint);
/* Clears a halt after a failed asynchronous transfer; it waits, so never call it from a transfer callback. */
int xhci_endpoint_recover(xhci_controller_t *controller, uint8_t slot_id, uint8_t endpoint_address);

/* Waits for *flag to become non-zero while processing events; returns 0, or -1 after timeout_ticks (100 Hz). */
int xhci_wait_for_flag(volatile int *flag, uint64_t timeout_ticks);
/* Sleeps without the xHCI lock, then takes it back at the depth the caller held it. */
void xhci_sleep_ticks(uint64_t ticks);
/* USB thread: sleeps until an xHCI interrupt arrives or some waiter processed events. */
void xhci_wait_for_work(void);
/* Ends the USB thread's xhci_wait_for_work, for a pause request. */
void xhci_work_signal(void);

/* Zeroed, physically contiguous DMA pages for rings and transfer buffers, within the controller's DMA limit (AC64). */
void *xhci_dma_allocate(const xhci_controller_t *controller, uint64_t page_count, uint64_t *physical_out);
