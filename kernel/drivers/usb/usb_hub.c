/* kernel/drivers/usb/usb_hub.c — USB 2 and USB 3 hubs: port power, status changes, reset and child enumeration (see docs/drivers/usb.md). */
#include "usb_hub.h"
#include "hal/platform/serial.h"
#include "mm/heap/heap.h"

#define USB_CLASS_HUB                9
#define HUB_PROTOCOL_MULTIPLE_TT     2
#define HUB_DESCRIPTOR_USB2          0x29
#define HUB_DESCRIPTOR_USB3          0x2A
#define HUB_DESCRIPTOR_READ_LENGTH   12
#define HUB_REQUEST_SET_HUB_DEPTH    12
#define HUB_MAXIMUM_HUBS             8
#define HUB_MAXIMUM_PORTS            31
#define HUB_MAXIMUM_DEPTH            5
#define HUB_STATUS_LENGTH            4

#define HUB_FEATURE_PORT_RESET       4
#define HUB_FEATURE_PORT_POWER       8
#define HUB_PORT_CONNECTION          0x0001
#define HUB_PORT_ENABLE              0x0002
#define HUB_PORT_LOW_SPEED           0x0200
#define HUB_PORT_HIGH_SPEED          0x0400
#define HUB_CHANGE_CONNECTION        0x0001
#define HUB_CHANGE_RESET             0x0010
#define HUB_CHANGE_BIT_COUNT         8

#define HUB_DEBOUNCE_TICKS           10
#define HUB_RESET_TIMEOUT_TICKS      50
#define HUB_RESET_RECOVERY_TICKS     2
#define HUB_RESTART_LIMIT            3
#define MILLISECONDS_PER_TICK        10

/* ClearFeature selector for each wPortChange bit: connection, enable, suspend, over-current, reset, then USB 3 only. */
static const uint8_t change_bit_features[HUB_CHANGE_BIT_COUNT] = { 16, 17, 18, 19, 20, 29, 25, 26 };

typedef struct {
    usb_device_t *device;
    uint8_t  port_count;
    uint8_t  endpoint_address;
    uint16_t status_length;
    uint8_t *status_buffer;
    uint64_t status_physical;
    uint32_t pending_ports;
    int      is_super_speed;
    int      needs_restart;
    int      restart_count;
} usb_hub_t;

static usb_hub_t *hubs[HUB_MAXIMUM_HUBS];

static int port_request(usb_hub_t *hub, uint8_t request, uint16_t feature, uint8_t port) {
    return usb_control_transfer(hub->device, USB_REQUEST_TYPE_CLASS | USB_REQUEST_RECIPIENT_OTHER, request, feature, port, 0);
}

static int port_status_read(usb_hub_t *hub, uint8_t port, uint16_t *status, uint16_t *change) {
    if (usb_control_transfer(hub->device, USB_REQUEST_DIRECTION_IN | USB_REQUEST_TYPE_CLASS | USB_REQUEST_RECIPIENT_OTHER,
                             USB_REQUEST_GET_STATUS, 0, port, HUB_STATUS_LENGTH) < HUB_STATUS_LENGTH) return -1;
    const uint8_t *buffer = hub->device->control_buffer;
    *status = (uint16_t)(buffer[0] | (buffer[1] << 8));
    *change = (uint16_t)(buffer[2] | (buffer[3] << 8));
    return 0;
}

static void port_changes_clear(usb_hub_t *hub, uint8_t port, uint16_t change) {
    for (int bit = 0; bit < HUB_CHANGE_BIT_COUNT; bit++)
        if (change & (1u << bit)) port_request(hub, USB_REQUEST_CLEAR_FEATURE, change_bit_features[bit], port);
}

static int port_reset(usb_hub_t *hub, uint8_t port, uint16_t *status) {
    uint16_t change = 0;
    if (port_request(hub, USB_REQUEST_SET_FEATURE, HUB_FEATURE_PORT_RESET, port) < 0) return -1;
    for (int tick = 0; tick < HUB_RESET_TIMEOUT_TICKS; tick++) {
        xhci_sleep_ticks(1);
        if (port_status_read(hub, port, status, &change) != 0) return -1;
        if (change & HUB_CHANGE_RESET) break;
    }
    port_changes_clear(hub, port, change);
    xhci_sleep_ticks(HUB_RESET_RECOVERY_TICKS);
    return (*status & HUB_PORT_ENABLE) ? 0 : -1;
}

static uint8_t port_speed(const usb_hub_t *hub, uint16_t status) {
    if (hub->is_super_speed) return XHCI_SPEED_SUPER;
    if (status & HUB_PORT_LOW_SPEED) return XHCI_SPEED_LOW;
    return (status & HUB_PORT_HIGH_SPEED) ? XHCI_SPEED_HIGH : XHCI_SPEED_FULL;
}

static void port_changed(usb_hub_t *hub, uint8_t port) {
    uint16_t status, change;
    if (port_status_read(hub, port, &status, &change) != 0) return;
    port_changes_clear(hub, port, change);
    usb_device_t *existing = usb_device_find_child(hub->device->controller, hub->device, port);
    int connected = (status & HUB_PORT_CONNECTION) != 0;
    if (existing && (!connected || (change & HUB_CHANGE_CONNECTION))) {
        usb_device_detach(existing);
        existing = NULL;
    }
    if (existing || !connected) return;
    xhci_sleep_ticks(HUB_DEBOUNCE_TICKS);
    if (port_reset(hub, port, &status) != 0) return;
    usb_device_attach(hub->device->controller, hub->device, port, port_speed(hub, status));
}

static void status_received(void *context, uint8_t completion_code, uint32_t length);

static int status_submit(usb_hub_t *hub) {
    return xhci_transfer_submit(hub->device->controller, hub->device->slot_id, hub->endpoint_address,
                                hub->status_physical, hub->status_length, status_received, hub);
}

/* The status-change bitmap has bit N set for port N; bit 0 is the hub itself. */
static void status_received(void *context, uint8_t completion_code, uint32_t length) {
    usb_hub_t *hub = context;
    if (completion_code != XHCI_COMPLETION_SUCCESS && completion_code != XHCI_COMPLETION_SHORT_PACKET) {
        hub->needs_restart = 1;
        return;
    }
    hub->restart_count = 0;   /* the limit counts consecutive failures, not failures over the hub's lifetime */
    for (uint32_t byte = 0; byte < length && byte < sizeof(uint32_t); byte++)
        hub->pending_ports |= (uint32_t)hub->status_buffer[byte] << (byte * 8);
    hub->pending_ports &= ~1u;
    if (status_submit(hub) != 0) hub->needs_restart = 1;
}

static void hub_poll(void) {
    for (int index = 0; index < HUB_MAXIMUM_HUBS; index++) {
        usb_hub_t *hub = hubs[index];
        if (!hub) continue;
        if (hub->needs_restart && hub->restart_count < HUB_RESTART_LIMIT) {
            hub->needs_restart = 0;
            hub->restart_count++;
            if (xhci_endpoint_recover(hub->device->controller, hub->device->slot_id, hub->endpoint_address) == 0) status_submit(hub);
        }
        for (uint8_t port = 1; port <= hub->port_count && hubs[index] == hub; port++) {
            if (!(hub->pending_ports & (1u << port))) continue;
            hub->pending_ports &= ~(1u << port);
            port_changed(hub, port);
        }
    }
}

static void hub_disconnect(void *driver_data) {
    usb_hub_t *hub = driver_data;
    for (int index = 0; index < HUB_MAXIMUM_HUBS; index++)
        if (hubs[index] == hub) hubs[index] = NULL;
    dma_free(hub->status_physical, 1);
    kfree(hub);
}

/* Reads the hub descriptor and tells the controller this slot is a hub. */
static int hub_describe(usb_hub_t *hub, const usb_interface_t *interface, uint8_t *power_on_delay_ticks) {
    usb_device_t *device = hub->device;
    uint8_t descriptor_type = hub->is_super_speed ? HUB_DESCRIPTOR_USB3 : HUB_DESCRIPTOR_USB2;
    if (usb_control_transfer(device, USB_REQUEST_DIRECTION_IN | USB_REQUEST_TYPE_CLASS | USB_REQUEST_RECIPIENT_DEVICE,
                             USB_REQUEST_GET_DESCRIPTOR, (uint16_t)(descriptor_type << 8), 0, HUB_DESCRIPTOR_READ_LENGTH) < 0) return -1;
    const uint8_t *descriptor = device->control_buffer;
    hub->port_count = descriptor[2] > HUB_MAXIMUM_PORTS ? HUB_MAXIMUM_PORTS : descriptor[2];
    uint8_t think_time = hub->is_super_speed ? 0 : (uint8_t)((descriptor[3] >> 5) & 0x3);
    *power_on_delay_ticks = (uint8_t)(descriptor[5] * 2 / MILLISECONDS_PER_TICK + 1);
    device->multiple_transaction_translators = interface->descriptor.interface_protocol == HUB_PROTOCOL_MULTIPLE_TT;
    if (xhci_device_mark_hub(device->controller, device->slot_id, hub->port_count,
                             device->multiple_transaction_translators, think_time) != 0) return -1;
    if (hub->is_super_speed)
        return usb_control_transfer(device, USB_REQUEST_TYPE_CLASS | USB_REQUEST_RECIPIENT_DEVICE,
                                    HUB_REQUEST_SET_HUB_DEPTH, device->depth, 0, 0) < 0 ? -1 : 0;
    return 0;
}

/* Tells the controller about the hub, starts the status endpoint and powers every port; the first poll looks at each. */
static int hub_start(usb_hub_t *hub, const usb_interface_t *interface) {
    uint8_t power_on_delay_ticks = 1;
    if (hub_describe(hub, interface, &power_on_delay_ticks) != 0
        || usb_endpoint_open(hub->device, usb_interface_find_endpoint(interface, USB_TRANSFER_TYPE_INTERRUPT, 1)) != 0
        || status_submit(hub) != 0) return -1;
    for (uint8_t port = 1; port <= hub->port_count; port++) {
        port_request(hub, USB_REQUEST_SET_FEATURE, HUB_FEATURE_PORT_POWER, port);
        hub->pending_ports |= 1u << port;
    }
    xhci_sleep_ticks(power_on_delay_ticks);
    return 0;
}

/* The children were detached before; the hub finds them again as new connections. */
static int hub_reset_resume(void *driver_data, const usb_interface_t *interface) {
    usb_hub_t *hub = driver_data;
    hub->pending_ports = 0;
    hub->needs_restart = 0;
    hub->restart_count = 0;
    return hub_start(hub, interface);
}

static void *hub_probe(usb_device_t *device, const usb_interface_t *interface) {
    const usb_endpoint_descriptor_t *endpoint = usb_interface_find_endpoint(interface, USB_TRANSFER_TYPE_INTERRUPT, 1);
    int free_index = 0;
    while (free_index < HUB_MAXIMUM_HUBS && hubs[free_index]) free_index++;
    if (!endpoint || free_index == HUB_MAXIMUM_HUBS || device->depth >= HUB_MAXIMUM_DEPTH) return NULL;

    usb_hub_t *hub = kmalloc(sizeof(usb_hub_t));
    if (!hub) return NULL;
    uint8_t *bytes = (uint8_t *)hub;
    for (size_t offset = 0; offset < sizeof(*hub); offset++) bytes[offset] = 0;
    hub->device = device;
    hub->endpoint_address = endpoint->endpoint_address;
    hub->status_length = endpoint->max_packet_size & 0x7FF;
    hub->is_super_speed = device->location.speed == XHCI_SPEED_SUPER;
    hub->status_buffer = xhci_dma_allocate(device->controller, 1, &hub->status_physical);
    if (!hub->status_buffer || hub_start(hub, interface) != 0) {
        if (hub->status_buffer) hub_disconnect(hub); else kfree(hub);
        serial_puts("[USB] hub setup failed\n");
        return NULL;
    }
    hubs[free_index] = hub;
    serial_puts("[USB] hub ready: ");
    serial_put_decimal(hub->port_count);
    serial_puts(" ports\n");
    return hub;
}

const usb_class_driver_t usb_hub_driver = {
    .interface_class = USB_CLASS_HUB,
    .probe = hub_probe,
    .disconnect = hub_disconnect,
    .poll = hub_poll,
    .reset_resume = hub_reset_resume,
};
