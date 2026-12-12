/* kernel/net/core/network_interface.c — interface registry, send/poll dispatch and link state (see docs/drivers/network.md). */
#include "network_interface.h"
#include "platform/serial.h"
#include <stddef.h>

static network_interface_t interfaces[NETWORK_INTERFACE_MAXIMUM];
static int interfaces_registered = 0;
static network_receive_handler_t receive_handler = NULL;

static void serial_put_mac_address(const uint8_t mac_address[MAC_ADDRESS_LENGTH]) {
    static const char hexadecimal_digits[] = "0123456789abcdef";
    for (int byte_index = 0; byte_index < MAC_ADDRESS_LENGTH; byte_index++) {
        char text[4] = { hexadecimal_digits[mac_address[byte_index] >> 4], hexadecimal_digits[mac_address[byte_index] & 0xF],
                         byte_index < MAC_ADDRESS_LENGTH - 1 ? ':' : '\0', '\0' };
        serial_puts(text);
    }
}

static void serial_put_link(const network_link_t *link) {
    if (!link->up) { serial_puts(" link down\n"); return; }
    serial_puts(" link up");
    if (link->speed_megabits_per_second) { serial_puts(", "); serial_put_decimal(link->speed_megabits_per_second); serial_puts(" Mbit/s"); }
    serial_puts(link->full_duplex ? ", full duplex\n" : ", half duplex\n");
}

static void interface_set_name(network_interface_t *interface) {
    static const char prefix[] = "eth";
    int length = 0;
    for (; prefix[length]; length++) interface->name[length] = prefix[length];
    interface->name[length++] = (char)('0' + interface->index);
    interface->name[length] = '\0';
}

network_interface_t *network_interface_register(const char *driver_name, const uint8_t mac_address[MAC_ADDRESS_LENGTH],
                                                const network_driver_operations_t *operations, void *driver_context) {
    if (interfaces_registered >= NETWORK_INTERFACE_MAXIMUM) {
        serial_puts("[NET] interface table full, ignoring "); serial_puts(driver_name); serial_puts("\n");
        return NULL;
    }
    network_interface_t *interface = &interfaces[interfaces_registered];
    interface->index = interfaces_registered++;
    interface_set_name(interface);
    interface->driver_name = driver_name;
    for (int byte_index = 0; byte_index < MAC_ADDRESS_LENGTH; byte_index++) interface->mac_address[byte_index] = mac_address[byte_index];
    interface->operations = operations;
    interface->driver_context = driver_context;
    interface->polling = 0;
    interface->interrupt_driven = 0;
    network_interface_refresh_link(interface);

    serial_puts("[NET] "); serial_puts(interface->name); serial_puts(" ("); serial_puts(driver_name);
    serial_puts(") MAC="); serial_put_mac_address(interface->mac_address);
    serial_put_link(&interface->link);
    return interface;
}

void network_interface_set_receive_handler(network_receive_handler_t handler) { receive_handler = handler; }

void network_interface_receive(network_interface_t *interface, const uint8_t *frame, uint16_t length) {
    if (receive_handler) receive_handler(interface, frame, length);
}

int network_interface_send(network_interface_t *interface, const uint8_t *frame, uint16_t length) {
    if (!interface || length > ETHERNET_MAXIMUM_FRAME_LENGTH) return -1;
    return interface->operations->send(interface, frame, length);
}

/* The polling flag stops re-entry when the stack sends (and waits for a reply) from inside a receive callback. */
int network_interface_poll(network_interface_t *interface) {
    if (!interface || interface->polling) return 0;
    interface->polling = 1;
    int handled = interface->operations->poll(interface, NETWORK_INTERFACE_POLL_BUDGET);
    interface->polling = 0;
    return handled;
}

int network_interface_poll_all(int *budget_exhausted) {
    int received = 0;
    *budget_exhausted = 0;
    for (int index = 0; index < interfaces_registered; index++) {
        int handled = network_interface_poll(&interfaces[index]);
        if (handled == NETWORK_INTERFACE_POLL_BUDGET) *budget_exhausted = 1;
        received += handled;
    }
    return received;
}

void network_interface_refresh_link(network_interface_t *interface) {
    interface->operations->read_link(interface, &interface->link);
}

int network_interface_count(void) { return interfaces_registered; }

network_interface_t *network_interface_at(int index) {
    return (index >= 0 && index < interfaces_registered) ? &interfaces[index] : NULL;
}

network_interface_t *network_interface_first_with_link(void) {
    for (int index = 0; index < interfaces_registered; index++) {
        network_interface_refresh_link(&interfaces[index]);
        if (interfaces[index].link.up) return &interfaces[index];
    }
    return NULL;
}
