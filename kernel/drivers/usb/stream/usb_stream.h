/* kernel/drivers/usb/stream/usb_stream.h — isochronous streams: a ring of service-interval packets on one endpoint (see docs/drivers/usb.md). */
#pragma once
#include "drivers/usb/usb.h"

#define USB_STREAM_MAXIMUM_PACKETS 128     /* half an xHCI ring, so queued TDs never meet the controller's dequeue pointer */
#define USB_STREAM_NO_DATA         (-1)    /* fill: nothing to send now; the stream idles until usb_stream_start */

typedef enum {
    USB_STREAM_PACKET_COMPLETE,     /* every byte moved */
    USB_STREAM_PACKET_SHORT,        /* fewer bytes moved than queued (normal for IN audio and video) */
    USB_STREAM_PACKET_MISSED,       /* the controller skipped the packet's service interval */
    USB_STREAM_PACKET_ERROR,        /* transaction error, babble or buffer overrun: the data is not valid */
    USB_STREAM_PACKET_CANCELLED,    /* usb_stream_stop or the unplug ended it before it ran */
    USB_STREAM_RING_EMPTY,          /* not a packet: the controller ran out of queued packets (underrun or overrun) */
} usb_stream_status_t;

typedef struct {
    uint8_t *data;                  /* the packet's DMA slot, valid until the callback returns; NULL for USB_STREAM_RING_EMPTY */
    uint32_t length;                /* IN: bytes received; OUT: bytes sent */
    usb_stream_status_t status;
    uint64_t sequence;              /* every queued packet gets the next number, from 0 */
} usb_stream_packet_t;

/* Callbacks run from xHCI event processing: they must not sleep and may only call usb_stream_start. */
typedef struct {
    int  (*fill)(void *context, uint8_t *data, uint32_t capacity);   /* OUT only: bytes to send, or USB_STREAM_NO_DATA */
    void (*complete)(void *context, const usb_stream_packet_t *packet);   /* every queued packet exactly once, in order */
    void *context;
    uint16_t packet_count;          /* packets queued ahead: 2..USB_STREAM_MAXIMUM_PACKETS service intervals of latency */
    uint16_t interrupt_interval;    /* packets per interrupt; the others complete in the same batch */
} usb_stream_configuration_t;

typedef struct {
    uint8_t interface_number;
    uint8_t alternate_setting;      /* selected on open, alternate 0 again on close */
    usb_endpoint_t endpoint;        /* from usb_alternate_setting_endpoint */
} usb_stream_endpoint_t;

typedef struct usb_stream usb_stream_t;

/* Configures the endpoint and selects the alternate setting; the stream starts idle. NULL on failure. */
usb_stream_t *usb_stream_open(usb_device_t *device, const usb_stream_endpoint_t *endpoint,
                              const usb_stream_configuration_t *configuration);
/* Queues every free packet (IN) or every packet fill provides (OUT). -1 once stopped for good (unplug, failed stop). */
int  usb_stream_start(usb_stream_t *stream);
/* Bounded by the xHCI command timeouts; queued packets complete as cancelled. Never call it from a callback. */
int  usb_stream_stop(usb_stream_t *stream);
/* Stops, deselects the alternate setting and frees the stream; the DMA buffer stays allocated if the device may still use it. */
void usb_stream_close(usb_stream_t *stream);
