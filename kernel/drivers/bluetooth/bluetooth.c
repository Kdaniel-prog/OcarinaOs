/* kernel/drivers/bluetooth/bluetooth.c — Bluetooth HCI over USB: reset, BD_ADDR, inquiry behind the bt_* API (see docs/drivers/usb.md). */
#include "bluetooth.h"
#include "hal/bus/pci.h"
#include "drivers/usb/usb.h"
#include "hal/platform/serial.h"
#include "mm/heap/heap.h"

#define USB_CLASS_WIRELESS_CONTROLLER    0xE0
#define USB_SUBCLASS_RADIO_FREQUENCY     0x01
#define USB_PROTOCOL_BLUETOOTH           0x01
#define PCI_CLASS_WIRELESS               0x0D
#define PCI_SUBCLASS_BLUETOOTH           0x11

#define HCI_OPCODE_INQUIRY               0x0401
#define HCI_OPCODE_RESET                 0x0C03
#define HCI_OPCODE_READ_BD_ADDR          0x1009
#define HCI_EVENT_INQUIRY_COMPLETE       0x01
#define HCI_EVENT_INQUIRY_RESULT         0x02
#define HCI_EVENT_COMMAND_COMPLETE       0x0E
#define HCI_EVENT_COMMAND_STATUS         0x0F
#define HCI_EVENT_INQUIRY_RESULT_RSSI    0x22
#define HCI_EVENT_EXTENDED_INQUIRY       0x2F
#define HCI_EVENT_HEADER_SIZE            2
#define HCI_EVENT_MAXIMUM                (HCI_EVENT_HEADER_SIZE + 255)
#define HCI_COMMAND_HEADER_SIZE          3
#define HCI_RETURN_PARAMETERS_MAXIMUM    16
#define HCI_INQUIRY_RESPONSE_SIZE        14
#define HCI_EXTENDED_INQUIRY_DATA_OFFSET 15
#define HCI_EXTENDED_INQUIRY_DATA_SIZE   240
#define HCI_INQUIRY_LENGTH               4      /* × 1.28 s */
#define HCI_COMMAND_TIMEOUT_TICKS        100
#define HCI_INQUIRY_TIMEOUT_TICKS        800
#define HCI_RESTART_LIMIT                3
#define BD_ADDRESS_SIZE                  6
#define EIR_TYPE_SHORT_NAME              0x08
#define EIR_TYPE_COMPLETE_NAME           0x09
#define BT_SCAN_MAXIMUM_RESULTS          16

typedef struct {
    usb_device_t *device;
    uint8_t  event_endpoint;
    uint16_t event_packet_size;
    uint8_t *event_dma;
    uint64_t event_dma_physical;
    uint8_t  event[HCI_EVENT_MAXIMUM];
    uint16_t event_length;
    uint16_t pending_opcode;
    volatile int command_done;
    uint8_t  command_status;
    uint8_t  return_parameters[HCI_RETURN_PARAMETERS_MAXIMUM];
    volatile int inquiry_done;
    int      ready;
    int      needs_restart;
    int      restart_count;
    int      result_count;
    bt_dev_t results[BT_SCAN_MAXIMUM_RESULTS];
} bluetooth_adapter_t;

static bluetooth_adapter_t *adapter = NULL;
static int pci_adapter_present = 0;
static bt_state_t adapter_state = BT_OFF;

static void text_copy(char *destination, const char *source, int capacity) {
    int index = 0;
    while (index < capacity - 1 && source[index]) { destination[index] = source[index]; index++; }
    destination[index] = '\0';
}

/* BD_ADDR travels least significant byte first; the text form starts with the most significant byte. */
static void address_format(const uint8_t *address, char *text) {
    static const char digits[] = "0123456789ABCDEF";
    for (int index = 0; index < BD_ADDRESS_SIZE; index++) {
        uint8_t byte = address[BD_ADDRESS_SIZE - 1 - index];
        text[index * 3] = digits[byte >> 4];
        text[index * 3 + 1] = digits[byte & 0xF];
        text[index * 3 + 2] = index == BD_ADDRESS_SIZE - 1 ? '\0' : ':';
    }
}

static const char *device_type_from_class(const uint8_t *class_of_device) {
    uint32_t device_class = class_of_device[0] | ((uint32_t)class_of_device[1] << 8) | ((uint32_t)class_of_device[2] << 16);
    uint32_t major = (device_class >> 8) & 0x1F;
    uint32_t minor = (device_class >> 2) & 0x3F;
    uint32_t peripheral_kind = (device_class >> 6) & 0x3;
    if (major == 1) return "Computer";
    if (major == 2) return "Phone";
    if (major == 4 && (minor == 1 || minor == 6)) return "Headphones";
    if (major == 4 && minor == 5) return "Speaker";
    if (major == 5 && peripheral_kind == 2) return "Mouse";
    if (major == 5 && (peripheral_kind == 1 || peripheral_kind == 3)) return "Keyboard";
    return "Unknown";
}

/* Extended inquiry response data: [length][type][data…] records. */
static void name_from_extended_inquiry(const uint8_t *data, int length, char *name) {
    int offset = 0;
    while (offset + 1 < length && data[offset]) {
        int record_length = data[offset];
        uint8_t type = data[offset + 1];
        if ((type == EIR_TYPE_COMPLETE_NAME || type == EIR_TYPE_SHORT_NAME) && offset + 1 + record_length <= length) {
            int name_length = record_length - 1 < 63 ? record_length - 1 : 63;
            for (int index = 0; index < name_length; index++) name[index] = (char)data[offset + 2 + index];
            name[name_length] = '\0';
            return;
        }
        offset += record_length + 1;
    }
}

static void result_add(const uint8_t *address, const uint8_t *class_of_device, int rssi, const uint8_t *inquiry_data) {
    char text[18];
    address_format(address, text);
    bt_dev_t *result = NULL;
    for (int index = 0; index < adapter->result_count; index++) {
        int same = 1;
        for (int character = 0; character < 17 && same; character++) same = adapter->results[index].address[character] == text[character];
        if (same) result = &adapter->results[index];
    }
    if (!result) {
        if (adapter->result_count == BT_SCAN_MAXIMUM_RESULTS) return;
        result = &adapter->results[adapter->result_count++];
        text_copy(result->address, text, sizeof(result->address));
        text_copy(result->name, "Unknown", sizeof(result->name));
        result->paired = 0;
    }
    text_copy(result->type, device_type_from_class(class_of_device), sizeof(result->type));
    result->rssi = rssi;
    if (inquiry_data) name_from_extended_inquiry(inquiry_data, HCI_EXTENDED_INQUIRY_DATA_SIZE, result->name);
}

/* Inquiry results are parsed as packed per-response records, as controllers send one response per event. */
static void inquiry_results_handle(uint8_t event_code, const uint8_t *parameters, int length) {
    int response_count = parameters[0];
    const uint8_t *response = parameters + 1;
    for (int index = 0; index < response_count; index++) {
        if (response + HCI_INQUIRY_RESPONSE_SIZE > parameters + length) return;
        if (event_code == HCI_EVENT_INQUIRY_RESULT) result_add(response, response + 9, 0, NULL);
        if (event_code == HCI_EVENT_INQUIRY_RESULT_RSSI) result_add(response, response + 8, (int8_t)response[13], NULL);
        if (event_code == HCI_EVENT_EXTENDED_INQUIRY) {
            int has_data = length >= HCI_EXTENDED_INQUIRY_DATA_OFFSET + HCI_EXTENDED_INQUIRY_DATA_SIZE;
            result_add(response, response + 8, (int8_t)response[13], has_data ? parameters + HCI_EXTENDED_INQUIRY_DATA_OFFSET : NULL);
            return;
        }
        response += HCI_INQUIRY_RESPONSE_SIZE;
    }
}

static void event_handle(const uint8_t *event) {
    uint8_t event_code = event[0];
    int length = event[1];
    const uint8_t *parameters = event + HCI_EVENT_HEADER_SIZE;
    if (event_code == HCI_EVENT_COMMAND_COMPLETE && length >= 4) {
        uint16_t opcode = (uint16_t)(parameters[1] | (parameters[2] << 8));
        if (opcode != adapter->pending_opcode) return;
        int return_length = length - 3 < HCI_RETURN_PARAMETERS_MAXIMUM ? length - 3 : HCI_RETURN_PARAMETERS_MAXIMUM;
        usb_memory_copy(adapter->return_parameters, parameters + 3, (size_t)return_length);
        adapter->command_status = parameters[3];
        adapter->command_done = 1;
    } else if (event_code == HCI_EVENT_COMMAND_STATUS && length >= 4) {
        if ((uint16_t)(parameters[2] | (parameters[3] << 8)) != adapter->pending_opcode) return;
        adapter->command_status = parameters[0];
        adapter->command_done = 1;
    } else if (event_code == HCI_EVENT_INQUIRY_COMPLETE) {
        adapter->inquiry_done = 1;
    } else if (length >= 1 && (event_code == HCI_EVENT_INQUIRY_RESULT || event_code == HCI_EVENT_INQUIRY_RESULT_RSSI
                               || event_code == HCI_EVENT_EXTENDED_INQUIRY)) {
        inquiry_results_handle(event_code, parameters, length);
    }
}

static void event_received(void *context, uint8_t completion_code, uint32_t length);

static int event_submit(bluetooth_adapter_t *bluetooth) {
    usb_device_t *device = bluetooth->device;
    return xhci_transfer_submit(device->controller, device->slot_id, bluetooth->event_endpoint,
                                bluetooth->event_dma_physical, bluetooth->event_packet_size, event_received, bluetooth);
}

/* Events larger than one packet arrive in pieces; the header's length says when one is complete. */
static void event_received(void *context, uint8_t completion_code, uint32_t length) {
    bluetooth_adapter_t *bluetooth = context;
    if (completion_code != XHCI_COMPLETION_SUCCESS && completion_code != XHCI_COMPLETION_SHORT_PACKET) {
        bluetooth->needs_restart = 1;
        return;
    }
    uint32_t space = HCI_EVENT_MAXIMUM - bluetooth->event_length;
    uint32_t copied = length < space ? length : space;
    usb_memory_copy(bluetooth->event + bluetooth->event_length, bluetooth->event_dma, copied);
    bluetooth->event_length = (uint16_t)(bluetooth->event_length + copied);
    if (bluetooth->event_length >= HCI_EVENT_HEADER_SIZE
        && bluetooth->event_length >= HCI_EVENT_HEADER_SIZE + bluetooth->event[1]) {
        event_handle(bluetooth->event);
        bluetooth->event_length = 0;
    } else if (length < bluetooth->event_packet_size) {
        bluetooth->event_length = 0;   /* a short packet ended a malformed event */
    }
    if (event_submit(bluetooth) != 0) bluetooth->needs_restart = 1;
}

/* Commands go to the control endpoint as class requests; their answer arrives as an event. */
static int hci_command(uint16_t opcode, const uint8_t *parameters, uint8_t parameter_length) {
    uint8_t *buffer = adapter->device->control_buffer;
    buffer[0] = (uint8_t)opcode;
    buffer[1] = (uint8_t)(opcode >> 8);
    buffer[2] = parameter_length;
    usb_memory_copy(buffer + HCI_COMMAND_HEADER_SIZE, parameters, parameter_length);
    adapter->pending_opcode = opcode;
    adapter->command_done = 0;
    if (usb_control_transfer(adapter->device, USB_REQUEST_TYPE_CLASS | USB_REQUEST_RECIPIENT_DEVICE, 0, 0, 0,
                             (uint16_t)(HCI_COMMAND_HEADER_SIZE + parameter_length)) < 0) return -1;
    if (xhci_wait_for_flag(&adapter->command_done, HCI_COMMAND_TIMEOUT_TICKS) != 0) return -1;
    return adapter->command_status == 0 ? 0 : -1;
}

static void bluetooth_poll(void) {
    if (!adapter || !adapter->needs_restart || adapter->restart_count >= HCI_RESTART_LIMIT) return;
    adapter->needs_restart = 0;
    adapter->restart_count++;
    if (xhci_endpoint_recover(adapter->device->controller, adapter->device->slot_id, adapter->event_endpoint) == 0)
        event_submit(adapter);
}

static void bluetooth_disconnect(void *driver_data) {
    bluetooth_adapter_t *bluetooth = driver_data;
    if (adapter == bluetooth) adapter = NULL;
    adapter_state = BT_OFF;
    dma_free(bluetooth->event_dma_physical, 1);
    kfree(bluetooth);
}

static void *bluetooth_probe(usb_device_t *device, const usb_interface_t *interface) {
    if (interface->descriptor.interface_subclass != USB_SUBCLASS_RADIO_FREQUENCY
        || interface->descriptor.interface_protocol != USB_PROTOCOL_BLUETOOTH || adapter) return NULL;
    const usb_endpoint_descriptor_t *endpoint = usb_interface_find_endpoint(interface, USB_TRANSFER_TYPE_INTERRUPT, 1);
    if (!endpoint) return NULL;

    bluetooth_adapter_t *bluetooth = kmalloc(sizeof(bluetooth_adapter_t));
    if (!bluetooth) return NULL;
    uint8_t *bytes = (uint8_t *)bluetooth;
    for (size_t offset = 0; offset < sizeof(*bluetooth); offset++) bytes[offset] = 0;
    bluetooth->device = device;
    bluetooth->event_endpoint = endpoint->endpoint_address;
    bluetooth->event_packet_size = endpoint->max_packet_size & 0x7FF;
    bluetooth->event_dma = xhci_dma_allocate(device->controller, 1, &bluetooth->event_dma_physical);
    if (!bluetooth->event_dma) { kfree(bluetooth); return NULL; }
    if (usb_endpoint_open(device, endpoint) != 0 || event_submit(bluetooth) != 0) {
        bluetooth_disconnect(bluetooth);
        return NULL;
    }
    adapter = bluetooth;

    /* Controllers that need vendor firmware first (Intel, Realtek) usually fail here (see docs/drivers/usb.md). */
    if (hci_command(HCI_OPCODE_RESET, NULL, 0) != 0 || hci_command(HCI_OPCODE_READ_BD_ADDR, NULL, 0) != 0) {
        serial_puts("[BT] USB HCI controller did not answer; it may need vendor firmware\n");
        return bluetooth;
    }
    char address[18];
    address_format(adapter->return_parameters + 1, address);
    bluetooth->ready = 1;
    adapter_state = BT_ON;
    serial_puts("[BT] USB HCI controller ready, BD_ADDR ");
    serial_puts(address);
    serial_puts("\n");
    return bluetooth;
}

const usb_class_driver_t bluetooth_usb_driver = {
    .interface_class = USB_CLASS_WIRELESS_CONTROLLER,
    .probe = bluetooth_probe,
    .disconnect = bluetooth_disconnect,
    .poll = bluetooth_poll,
};

/* ── Public API ───────────────────────────────────────────────────────────── */

int bt_init(void) {
    pci_adapter_present = pci_find_next_by_class(PCI_CLASS_WIRELESS, PCI_SUBCLASS_BLUETOOTH, NULL) != NULL;
    if (pci_adapter_present) serial_puts("[BT] PCI Bluetooth controller found; only USB HCI has a driver\n");
    return bt_has_adapter() ? 0 : -1;
}

int bt_has_adapter(void) { return adapter != NULL || pci_adapter_present; }

int bt_scan(bt_dev_t *out, int max) {
    if (!adapter || !adapter->ready) { serial_puts("[BT] scan: no working adapter\n"); return -1; }
    static const uint8_t inquiry_parameters[] = { 0x33, 0x8B, 0x9E, HCI_INQUIRY_LENGTH, 0 };   /* general inquiry access code */
    adapter->result_count = 0;
    adapter->inquiry_done = 0;
    adapter_state = BT_SCANNING;
    if (hci_command(HCI_OPCODE_INQUIRY, inquiry_parameters, sizeof(inquiry_parameters)) == 0)
        xhci_wait_for_flag(&adapter->inquiry_done, HCI_INQUIRY_TIMEOUT_TICKS);
    adapter_state = BT_ON;
    if (!adapter) return -1;   /* unplugged while scanning */
    int count = adapter->result_count < max ? adapter->result_count : max;
    usb_memory_copy(out, adapter->results, (size_t)count * sizeof(bt_dev_t));
    return count;
}

int bt_pair(const char *address) {
    (void)address;
    return -1;
}

int bt_unpair(const char *address) {
    (void)address;
    return -1;
}

bt_state_t bt_status(void) { return adapter_state; }
