/* kernel/drivers/usb/usb.c — USB core: enumeration, configuration, class driver dispatch, hotplug (see docs/drivers/usb.md). */
#include "usb.h"
#include "drivers/usb/hid/hid_report.h"
#include "hal/platform/serial.h"
#include "mm/heap/heap.h"
#include "sched/process.h"
#include "sched/sched.h"
#include "hal/platform/time/system_timer.h"
#include "power/sleep/system_sleep.h"
#include "core/kernel_services.h"

#define USB_MAXIMUM_DEVICES             32
#define USB_ROUTE_PORT_LIMIT            15
#define USB_ROUTE_BITS_PER_TIER         4
#define USB_DEVICE_DESCRIPTOR_PREFIX    8
#define USB_HID_DESCRIPTOR_SIZE         9
#define USB_CONNECT_DEBOUNCE_TICKS      10
#define USB_SUPER_SPEED_PACKET_SIZE     512
#define USB_HIGH_SPEED_PACKET_SIZE      64
#define USB_FULL_SPEED_PACKET_SIZE      8
#define USB_PACKET_SIZE_MASK            0x7FF
#define USB_HIGH_BANDWIDTH_SHIFT        11      /* wMaxPacketSize bits 12:11: extra transactions per microframe */
#define USB_HIGH_BANDWIDTH_MASK         0x3
#define USB_COMPANION_SIZE              6
#define USB_COMPANION_MULT_MASK         0x3
#define USB_PAUSE_TIMEOUT_TICKS         200
#define EBUSY                           16
#define EIO                             5

static volatile int pause_requests;              /* suspended controllers: the USB thread stays parked while any exists */
static volatile int thread_parked;
static wait_queue_t pause_wait_queue = WAIT_QUEUE_INITIALIZER;

static usb_device_t *devices[USB_MAXIMUM_DEVICES];

static const char *speed_name(uint8_t speed) {
    switch (speed) {
    case XHCI_SPEED_LOW:   return "low";
    case XHCI_SPEED_FULL:  return "full";
    case XHCI_SPEED_HIGH:  return "high";
    case XHCI_SPEED_SUPER: return "super";
    default:               return "unknown";
    }
}

int usb_control_transfer(usb_device_t *device, uint8_t request_type, uint8_t request,
                         uint16_t value, uint16_t index, uint16_t length) {
    if (length > USB_CONTROL_BUFFER_SIZE) return -1;
    return xhci_control_transfer(device->controller, device->slot_id, request_type, request, value, index,
                                 device->control_buffer_physical, length);
}

int usb_endpoint_open(usb_device_t *device, const usb_endpoint_descriptor_t *descriptor) {
    const usb_endpoint_t *endpoint = (const usb_endpoint_t *)descriptor;
    xhci_endpoint_configuration_t configuration = {
        .endpoint_address = descriptor->endpoint_address, .attributes = descriptor->attributes, .interval = descriptor->interval,
        .max_burst = endpoint->max_burst, .mult = endpoint->mult, .max_packet_size = descriptor->max_packet_size & USB_PACKET_SIZE_MASK,
        .bytes_per_interval = endpoint->bytes_per_interval,
    };
    return xhci_endpoint_configure(device->controller, device->slot_id, &configuration);
}

static int endpoint_matches(const usb_endpoint_descriptor_t *endpoint, uint8_t transfer_type, int direction_in) {
    int is_in = (endpoint->endpoint_address & USB_ENDPOINT_DIRECTION_IN) != 0;
    return (endpoint->attributes & USB_TRANSFER_TYPE_MASK) == transfer_type && is_in == !!direction_in;
}

const usb_endpoint_descriptor_t *usb_interface_find_endpoint(const usb_interface_t *interface,
                                                             uint8_t transfer_type, int direction_in) {
    for (int index = 0; index < interface->endpoint_count; index++) {
        const usb_endpoint_descriptor_t *endpoint = &interface->endpoints[index].descriptor;
        if (endpoint_matches(endpoint, transfer_type, direction_in)) return endpoint;
    }
    return NULL;
}

usb_device_t *usb_device_find_child(xhci_controller_t *controller, const usb_device_t *parent, uint8_t port) {
    for (int index = 0; index < USB_MAXIMUM_DEVICES; index++) {
        usb_device_t *device = devices[index];
        if (device && device->controller == controller && device->parent == parent && device->port == port) return device;
    }
    return NULL;
}

/* ── Enumeration ──────────────────────────────────────────────────────────── */

/* A short descriptor fails: the rest of the buffer would be stale data from an earlier request. */
static int descriptor_read(usb_device_t *device, uint8_t type, uint16_t length) {
    int received = usb_control_transfer(device, USB_REQUEST_DIRECTION_IN | USB_REQUEST_RECIPIENT_DEVICE,
                                        USB_REQUEST_GET_DESCRIPTOR, (uint16_t)(type << 8), 0, length);
    return received < length ? -1 : received;
}

static void location_compute(usb_device_t *device, uint8_t speed) {
    xhci_device_location_t *location = &device->location;
    const usb_device_t *parent = device->parent;
    location->speed = speed;
    if (!parent) {
        location->root_port = device->port;
        return;
    }
    uint32_t route_port = device->port > USB_ROUTE_PORT_LIMIT ? USB_ROUTE_PORT_LIMIT : device->port;
    location->root_port = parent->location.root_port;
    location->route_string = parent->location.route_string | (route_port << (USB_ROUTE_BITS_PER_TIER * parent->depth));
    device->depth = (uint8_t)(parent->depth + 1);
    if (speed != XHCI_SPEED_LOW && speed != XHCI_SPEED_FULL) return;
    /* Low/full-speed devices talk through the nearest high-speed hub's transaction translator. */
    if (parent->location.speed == XHCI_SPEED_HIGH) {
        location->transaction_translator_slot = parent->slot_id;
        location->transaction_translator_port = device->port;
        location->multiple_transaction_translators = parent->multiple_transaction_translators;
    } else {
        location->transaction_translator_slot = parent->location.transaction_translator_slot;
        location->transaction_translator_port = parent->location.transaction_translator_port;
        location->multiple_transaction_translators = parent->location.multiple_transaction_translators;
    }
}

static uint16_t default_packet_size(uint8_t speed) {
    if (speed == XHCI_SPEED_SUPER) return USB_SUPER_SPEED_PACKET_SIZE;
    if (speed == XHCI_SPEED_HIGH) return USB_HIGH_SPEED_PACKET_SIZE;
    return USB_FULL_SPEED_PACKET_SIZE;
}

/* Full-speed devices may use 8–64 bytes on endpoint 0; SuperSpeed reports it as a power of two. */
static int control_packet_size_discover(usb_device_t *device) {
    if (descriptor_read(device, USB_DESCRIPTOR_DEVICE, USB_DEVICE_DESCRIPTOR_PREFIX) < 0) return -1;
    uint8_t reported = device->control_buffer[USB_DEVICE_DESCRIPTOR_PREFIX - 1];
    // Like Linux usb_ep0_reinit: SuperSpeed uses 512 (exponent 9); others need 8, 16, 32 or 64.
    int super_speed = device->location.speed == XHCI_SPEED_SUPER;
    uint16_t packet_size = super_speed ? USB_SUPER_SPEED_PACKET_SIZE : reported;
    if (!super_speed && (reported < USB_FULL_SPEED_PACKET_SIZE || reported > USB_HIGH_SPEED_PACKET_SIZE || (reported & (reported - 1))))
        return -1;
    if (packet_size == default_packet_size(device->location.speed)) return 0;
    return xhci_control_endpoint_update(device->controller, device->slot_id, packet_size);
}

static int endpoint_periodic(const usb_endpoint_t *endpoint) {
    uint8_t transfer_type = endpoint->descriptor.attributes & USB_TRANSFER_TYPE_MASK;
    return transfer_type == USB_TRANSFER_TYPE_ISOCHRONOUS || transfer_type == USB_TRANSFER_TYPE_INTERRUPT;
}

/* USB 2.0 section 9.6.6: a high-speed periodic endpoint may move up to 3 packets per microframe. */
static void endpoint_parse(usb_endpoint_t *endpoint, const uint8_t *descriptor, uint8_t speed) {
    usb_memory_copy(&endpoint->descriptor, descriptor, sizeof(usb_endpoint_descriptor_t));
    uint16_t packet = endpoint->descriptor.max_packet_size;
    int high_bandwidth = speed == XHCI_SPEED_HIGH && endpoint_periodic(endpoint);
    endpoint->max_burst = high_bandwidth ? (uint8_t)((packet >> USB_HIGH_BANDWIDTH_SHIFT) & USB_HIGH_BANDWIDTH_MASK) : 0;
    endpoint->mult = 0;
    endpoint->bytes_per_interval = (uint32_t)(packet & USB_PACKET_SIZE_MASK) * (endpoint->max_burst + 1u);
}

/* USB 3.2 section 9.6.7: bMaxBurst, bmAttributes (Mult for isochronous) and wBytesPerInterval. */
static void endpoint_companion_parse(usb_endpoint_t *endpoint, const uint8_t *descriptor) {
    endpoint->max_burst = descriptor[2];
    if ((endpoint->descriptor.attributes & USB_TRANSFER_TYPE_MASK) == USB_TRANSFER_TYPE_ISOCHRONOUS)
        endpoint->mult = descriptor[3] & USB_COMPANION_MULT_MASK;
    if (endpoint_periodic(endpoint)) endpoint->bytes_per_interval = (uint32_t)(descriptor[4] | descriptor[5] << 8);
}

static void interfaces_parse(usb_device_t *device, uint16_t total_length) {
    usb_interface_t *current = NULL;
    usb_endpoint_t *last_endpoint = NULL;
    uint32_t offset = 0;
    while (offset + 2 <= total_length) {
        const uint8_t *descriptor = device->configuration + offset;
        uint8_t length = descriptor[0];
        if (length < 2 || offset + length > total_length) break;
        if (descriptor[1] == USB_DESCRIPTOR_INTERFACE && length >= sizeof(usb_interface_descriptor_t)) {
            const usb_interface_descriptor_t *interface = (const usb_interface_descriptor_t *)descriptor;
            current = NULL;
            last_endpoint = NULL;
            if (interface->alternate_setting == 0 && device->interface_count < USB_MAXIMUM_INTERFACES) {
                current = &device->interfaces[device->interface_count++];
                usb_memory_copy(&current->descriptor, interface, sizeof(*interface));
            }
        } else if (descriptor[1] == USB_DESCRIPTOR_ENDPOINT && length >= sizeof(usb_endpoint_descriptor_t)
                   && current && current->endpoint_count < USB_MAXIMUM_INTERFACE_ENDPOINTS) {
            last_endpoint = &current->endpoints[current->endpoint_count++];
            endpoint_parse(last_endpoint, descriptor, device->location.speed);
        } else if (descriptor[1] == USB_DESCRIPTOR_SUPERSPEED_ENDPOINT_COMPANION && length >= USB_COMPANION_SIZE && last_endpoint) {
            endpoint_companion_parse(last_endpoint, descriptor);
        } else if (descriptor[1] == USB_DESCRIPTOR_HID && length >= USB_HID_DESCRIPTOR_SIZE && current) {
            // bcdHID, country, descriptor count, then (type, length) pairs; the first pair is the report descriptor.
            if (descriptor[6] == USB_DESCRIPTOR_HID_REPORT) current->hid_report_descriptor_length = (uint16_t)(descriptor[7] | descriptor[8] << 8);
        }
        offset += length;
    }
}

int usb_alternate_setting_find(const usb_device_t *device, uint8_t interface_number, uint8_t alternate,
                               usb_descriptor_range_t *range) {
    range->start = NULL;
    range->speed = device->location.speed;
    uint32_t offset = 0;
    while (offset + 2 <= device->configuration_length) {
        const uint8_t *descriptor = device->configuration + offset;
        uint8_t length = descriptor[0];
        if (length < 2 || offset + length > device->configuration_length) break;
        int interface = descriptor[1] == USB_DESCRIPTOR_INTERFACE && length >= sizeof(usb_interface_descriptor_t);
        if (range->start && (interface || descriptor[1] == USB_DESCRIPTOR_INTERFACE_ASSOCIATION)) break;
        if (interface && descriptor[2] == interface_number && descriptor[3] == alternate) range->start = descriptor;
        offset += length;
        if (range->start) range->length = (uint16_t)(device->configuration + offset - range->start);
    }
    return range->start ? 0 : -1;
}

int usb_alternate_setting_endpoint(const usb_descriptor_range_t *range, uint8_t transfer_type, int direction_in,
                                   usb_endpoint_t *endpoint) {
    int found = 0;
    for (uint32_t offset = 0; offset + 2 <= range->length; offset += range->start[offset]) {
        const uint8_t *descriptor = range->start + offset;
        if (descriptor[0] < 2 || offset + descriptor[0] > range->length) break;
        if (found) {   /* a SuperSpeed companion directly follows its endpoint */
            if (descriptor[1] == USB_DESCRIPTOR_SUPERSPEED_ENDPOINT_COMPANION && descriptor[0] >= USB_COMPANION_SIZE)
                endpoint_companion_parse(endpoint, descriptor);
            return 0;
        }
        if (descriptor[1] == USB_DESCRIPTOR_ENDPOINT && descriptor[0] >= sizeof(usb_endpoint_descriptor_t)
            && endpoint_matches((const usb_endpoint_descriptor_t *)descriptor, transfer_type, direction_in)) {
            endpoint_parse(endpoint, descriptor, range->speed);
            found = 1;
        }
    }
    return found ? 0 : -1;
}

int usb_interface_select_alternate(usb_device_t *device, uint8_t interface_number, uint8_t alternate) {
    return usb_control_transfer(device, USB_REQUEST_RECIPIENT_INTERFACE, USB_REQUEST_SET_INTERFACE, alternate, interface_number, 0) < 0 ? -1 : 0;
}

static int configuration_select(usb_device_t *device) {
    if (descriptor_read(device, USB_DESCRIPTOR_CONFIGURATION, sizeof(usb_configuration_descriptor_t)) < 0) return -1;
    const usb_configuration_descriptor_t *configuration = (const usb_configuration_descriptor_t *)device->control_buffer;
    uint16_t total_length = configuration->total_length;
    device->configuration_value = configuration->configuration_value;
    if (total_length > USB_CONTROL_BUFFER_SIZE) total_length = USB_CONTROL_BUFFER_SIZE;
    if (descriptor_read(device, USB_DESCRIPTOR_CONFIGURATION, total_length) < 0) return -1;
    device->configuration = kmalloc(total_length);
    if (!device->configuration) return -1;
    usb_memory_copy(device->configuration, device->control_buffer, total_length);
    device->configuration_length = total_length;
    interfaces_parse(device, total_length);
    return usb_control_transfer(device, USB_REQUEST_RECIPIENT_DEVICE, USB_REQUEST_SET_CONFIGURATION, device->configuration_value, 0, 0);
}

static void device_log(const usb_device_t *device) {
    serial_puts("[USB] device ");
    serial_put_hex(device->descriptor.vendor_id, 4);
    serial_putc(':');
    serial_put_hex(device->descriptor.product_id, 4);
    serial_puts(", ");
    serial_puts(speed_name(device->location.speed));
    serial_puts(" speed, port ");
    serial_put_decimal(device->port);
    serial_puts(", depth ");
    serial_put_decimal(device->depth);
    serial_puts(", ");
    serial_put_decimal(device->interface_count);
    serial_puts(" interfaces\n");
}

static void device_free(usb_device_t *device) {
    if (device->slot_id) xhci_device_destroy(device->controller, device->slot_id);
    if (device->control_buffer) dma_free(device->control_buffer_physical, 1);
    if (device->configuration) kfree(device->configuration);
    kfree(device);
}

usb_device_t *usb_device_attach(xhci_controller_t *controller, usb_device_t *parent, uint8_t port, uint8_t speed) {
    int free_index = 0;
    while (free_index < USB_MAXIMUM_DEVICES && devices[free_index]) free_index++;
    if (free_index == USB_MAXIMUM_DEVICES) return NULL;

    usb_device_t *device = kmalloc(sizeof(usb_device_t));
    if (!device) return NULL;
    uint8_t *bytes = (uint8_t *)device;
    for (size_t offset = 0; offset < sizeof(*device); offset++) bytes[offset] = 0;
    device->controller = controller;
    device->parent = parent;
    device->port = port;
    location_compute(device, speed);

    device->control_buffer = xhci_dma_allocate(controller, 1, &device->control_buffer_physical);
    if (device->control_buffer)
        device->slot_id = xhci_device_create(controller, &device->location, default_packet_size(speed));
    if (!device->slot_id || control_packet_size_discover(device) != 0
        || descriptor_read(device, USB_DESCRIPTOR_DEVICE, sizeof(usb_device_descriptor_t)) < 0) {
        serial_puts("[USB] enumeration failed on port ");
        serial_put_decimal(port);
        serial_puts("\n");
        device_free(device);
        return NULL;
    }
    usb_memory_copy(&device->descriptor, device->control_buffer, sizeof(usb_device_descriptor_t));
    if (configuration_select(device) != 0) {
        serial_puts("[USB] configuration failed\n");
        device_free(device);
        return NULL;
    }
    devices[free_index] = device;
    device_log(device);
    usb_bus_device_add(device);
    return device;
}

/* Children go first, then the slot (so no callback can fire any more), then the driver state. */
void usb_device_detach(usb_device_t *device) {
    for (int index = 0; index < USB_MAXIMUM_DEVICES; index++)
        if (devices[index] && devices[index]->parent == device) usb_device_detach(devices[index]);
    for (int index = 0; index < USB_MAXIMUM_DEVICES; index++)
        if (devices[index] == device) devices[index] = NULL;
    xhci_device_destroy(device->controller, device->slot_id);
    device->slot_id = 0;
    usb_bus_device_remove(device);
    serial_puts("[USB] device removed from port ");
    serial_put_decimal(device->port);
    serial_puts("\n");
    device_free(device);
}

/* ── Root hub hotplug ─────────────────────────────────────────────────────── */

static void root_port_changed(xhci_controller_t *controller, uint8_t port) {
    usb_device_t *existing = usb_device_find_child(controller, NULL, port);
    int connected = xhci_port_connected(controller, port);
    if (existing && !connected) usb_device_detach(existing);
    if (existing || !connected) return;
    xhci_sleep_ticks(USB_CONNECT_DEBOUNCE_TICKS);
    if (!xhci_port_connected(controller, port) || xhci_port_reset(controller, port) != 0) return;
    usb_device_attach(controller, NULL, port, xhci_port_speed(controller, port));
}

static void usb_service(void) {
    xhci_process_all_events();
    for (int index = 0; index < xhci_controller_count(); index++) {
        xhci_controller_t *controller = xhci_controller_at(index);
        int port;
        while ((port = xhci_next_port_change(controller)) != 0) root_port_changed(controller, (uint8_t)port);
    }
    usb_bus_poll_drivers();
}

/* ── System sleep (docs/drivers/usb.md#system-sleep) ─────────────────────── */

static int pause_lifted(void *context) { (void)context; return pause_requests == 0; }
static int thread_is_parked(void *context) { (void)context; return thread_parked; }

static void thread_park(void) {
    thread_parked = 1;
    wait_queue_wake_all(&pause_wait_queue);
    wait_queue_wait(&pause_wait_queue, pause_lifted, NULL);
    thread_parked = 0;
}

/* Parks the USB thread between two jobs, so hotplug and class-driver work never meet a halted controller. */
static int thread_pause(void) {
    if (pause_requests++) return 0;
    xhci_work_signal();
    if (wait_queue_wait_timeout(&pause_wait_queue, thread_is_parked, NULL, tick_count + USB_PAUSE_TIMEOUT_TICKS)) return 0;
    pause_requests--;
    return -EBUSY;
}

static void thread_resume(void) {
    if (pause_requests && --pause_requests == 0) wait_queue_wake_all(&pause_wait_queue);
}

/* Linux usb_reset_and_verify_device: a new slot, the same descriptor, the old configuration, then each interface driver. */
static int device_reset_resume(usb_device_t *device) {
    xhci_controller_t *controller = device->controller;
    if (!xhci_port_connected(controller, device->port) || xhci_port_reset(controller, device->port) != 0
        || xhci_port_speed(controller, device->port) != device->location.speed) return -1;
    device->slot_id = xhci_device_create(controller, &device->location, default_packet_size(device->location.speed));
    if (!device->slot_id || control_packet_size_discover(device) != 0
        || descriptor_read(device, USB_DESCRIPTOR_DEVICE, sizeof(usb_device_descriptor_t)) < 0) return -1;
    const uint8_t *now = device->control_buffer, *before = (const uint8_t *)&device->descriptor;
    for (size_t offset = 0; offset < sizeof(usb_device_descriptor_t); offset++)
        if (now[offset] != before[offset]) return -1;
    if (usb_control_transfer(device, USB_REQUEST_RECIPIENT_DEVICE, USB_REQUEST_SET_CONFIGURATION, device->configuration_value, 0, 0) < 0)
        return -1;
    return usb_bus_device_reset_resume(device);
}

/* The controller dropped every slot: hubs re-enumerate their children, root devices are reset and kept when unchanged. */
static void devices_reset_resume(xhci_controller_t *controller) {
    for (int index = 0; index < USB_MAXIMUM_DEVICES; index++)
        if (devices[index] && devices[index]->controller == controller) devices[index]->slot_id = 0;
    for (int index = 0; index < USB_MAXIMUM_DEVICES; index++)
        if (devices[index] && devices[index]->controller == controller && devices[index]->depth) usb_device_detach(devices[index]);
    for (int index = 0; index < USB_MAXIMUM_DEVICES; index++) {
        usb_device_t *device = devices[index];
        if (!device || device->controller != controller || device_reset_resume(device) == 0) continue;
        serial_puts("[USB] device on port ");
        serial_put_decimal(device->port);
        serial_puts(" not restored after sleep, enumerating it again\n");
        usb_device_detach(device);
    }
}

/* s2idle keeps the controller running so a key press wakes the system; S3 halts it. */
static int controller_suspend(device_t *device) {
    if (system_sleep_target() == SYSTEM_SLEEP_IDLE) {
        device->wakeup_armed = 1;
        return 0;
    }
    int result = thread_pause();
    if (result) return result;
    if (xhci_controller_suspend(device->driver_data) == 0) return 0;
    thread_resume();
    return -EIO;
}

static int controller_resume(device_t *device) {
    if (device->wakeup_armed) {
        device->wakeup_armed = 0;
        return 0;
    }
    int state = xhci_controller_resume(device->driver_data);
    if (state > 0) devices_reset_resume(device->driver_data);
    thread_resume();
    return state < 0 ? -EIO : 0;
}

static const device_power_operations_t controller_power = { .suspend = controller_suspend, .resume = controller_resume };

/* Enumeration waits for slow devices, so controller start and hotplug run on their own thread. */
static void usb_thread(void) {
    serial_puts(hid_report_self_test() ? "[USB] HID report parser self-test: joystick mapped like Linux\n"
                                       : "[USB] HID report parser self-test FAILED\n");
    usb_bus_initialize();
    if (!xhci_initialize(&controller_power)) thread_exit();
    for (;;) {
        usb_service();
        xhci_wait_for_work();
        if (pause_requests) thread_park();
    }
}

void usb_initialize(void) {
    kernel_thread_start(usb_thread);
}
