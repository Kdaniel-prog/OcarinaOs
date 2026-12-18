/* kernel/net/core/network_interface.c — interface registry, loopback, transmit/receive dispatch and link state (see docs/drivers/network.md). */
#include "network_interface.h"
#include "net/ip/route.h"
#include "net/ipv4/dhcp/dhcp.h"
#include "net/ipv6/addrconf/addrconf.h"
#include "net/dns/resolver.h"
#include "net/core/neighbour/neighbour.h"
#include "net/core/network_lock.h"
#include "hal/cpu/spinlock.h"
#include "compatibility/linux/linux_uapi.h"
#include "hal/platform/serial.h"
#include "mm/heap/heap.h"
#include <stddef.h>

#define IFA_F_PERMANENT   0x80
#define RT_SCOPE_HOST     254
#define LOOPBACK_INDEX    1

static network_interface_t loopback_interface;
static network_interface_t *interfaces[NETWORK_INTERFACE_MAXIMUM];   /* sorted by index; lo first */
static int interfaces_registered = 0;
static int next_index = LOOPBACK_INDEX + 1;   /* Linux hands out ifindexes in increasing order and does not reuse them soon */
static int ethernet_names_used = 0;
static network_receive_handler_t receive_handler = NULL;
static network_packet_queue_t deferred_frames;   /* each packet's interface_index says where it arrived */
static spinlock_t deferred_lock = SPINLOCK_INITIALIZER;   /* a driver hands frames over without the network lock */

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

/* prefix followed by number (none when negative), cut to fit IFNAMSIZ. */
static void copy_name(char *destination, const char *prefix, int number) {
    int digits = number < 0 ? 0 : number < 10 ? 1 : 2, length = 0;
    for (; length < NETWORK_INTERFACE_NAME_LENGTH - 1 - digits && prefix[length]; length++) destination[length] = prefix[length];
    if (number >= 10) destination[length++] = (char)('0' + number / 10);
    if (number >= 0) destination[length++] = (char)('0' + number % 10);
    destination[length] = '\0';
}

/* The loopback interface always holds position 0 and ifindex 1, as on Linux. */
static void loopback_initialize(void) {
    network_interface_t *loopback = &loopback_interface;
    loopback->index = LOOPBACK_INDEX;
    copy_name(loopback->name, "lo", -1);
    loopback->driver_name = "loopback";
    loopback->hardware_type = ARPHRD_LOOPBACK;
    loopback->mtu = LOOPBACK_MTU;
    loopback->administrative_flags = IFF_UP | IFF_LOOPBACK;
    loopback->link.up = 1;
    loopback->link.full_duplex = 1;
    loopback->interrupt_driven = 1;
    interfaces[0] = loopback;
    interfaces_registered = 1;
    network_interface_set_address(loopback, &(network_address_request_t){ IP4_LOOPBACK, 8, IFA_F_PERMANENT, 0, 0 });
    loopback->ipv4.scope = RT_SCOPE_HOST;
    network_interface_device_add(loopback);
}

network_interface_t *network_interface_loopback(void) {
    if (!interfaces_registered) loopback_initialize();
    return &loopback_interface;
}

int network_interface_allocate_index(void) {
    network_lock_acquire();
    network_interface_loopback();
    int index = next_index < INT32_MAX ? next_index++ : -1;
    network_lock_release();
    return index;
}

static network_interface_t *interface_add(const network_interface_description_t *description) {
    if (interfaces_registered >= NETWORK_INTERFACE_MAXIMUM) {
        serial_puts("[NET] interface table full, ignoring "); serial_puts(description->driver_name); serial_puts("\n");
        return NULL;
    }
    network_interface_t *interface = kmalloc(sizeof(network_interface_t));
    if (!interface) return NULL;
    memory_set(interface, 0, sizeof(network_interface_t));
    interface->index = network_interface_allocate_index();
    if (interface->index < 0) { kfree(interface); return NULL; }
    interfaces[interfaces_registered++] = interface;   // the newest index is the largest, so the table stays sorted
    if (description->name) copy_name(interface->name, description->name, -1);
    else copy_name(interface->name, "eth", ethernet_names_used++);
    interface->driver_name = description->driver_name;
    memory_copy(interface->mac_address, description->mac_address, MAC_ADDRESS_LENGTH);
    memory_copy(interface->permanent_mac_address, description->mac_address, MAC_ADDRESS_LENGTH);
    interface->hardware_type = ARPHRD_ETHER;
    interface->mtu = ETHERNET_MTU;
    interface->administrative_flags = IFF_UP | IFF_BROADCAST | IFF_MULTICAST;
    interface->operations = description->operations;
    interface->driver_context = description->driver_context;
    interface->operations->read_link(interface, &interface->link);

    serial_puts("[NET] "); serial_puts(interface->name); serial_puts(" ("); serial_puts(interface->driver_name);
    serial_puts(") MAC="); serial_put_mac_address(interface->mac_address);
    serial_put_link(&interface->link);
    network_interface_device_add(interface);
    return interface;
}

network_interface_t *network_interface_add(const network_interface_description_t *description) {
    network_lock_acquire();
    network_interface_t *interface = interface_add(description);
    network_lock_release();
    return interface;
}

network_interface_t *network_interface_register(const char *driver_name, const uint8_t mac_address[MAC_ADDRESS_LENGTH],
                                                const network_driver_operations_t *operations, void *driver_context) {
    network_interface_description_t description = { driver_name, NULL, mac_address, operations, driver_context };
    return network_interface_add(&description);
}

static int position_of(int index) {
    int low = 0, high = interfaces_registered - 1;
    while (low <= high) {
        int middle = low + (high - low) / 2;
        if (interfaces[middle]->index == index) return middle;
        if (interfaces[middle]->index < index) low = middle + 1; else high = middle - 1;
    }
    return -1;
}

static void interface_unregister(network_interface_t *interface) {
    int position = position_of(interface->index);
    if (position <= 0) return;   // not registered, or the loopback interface
    serial_puts("[NET] "); serial_puts(interface->name); serial_puts(" removed\n");
    if (interface->administrative_flags & IFF_UP) network_interface_set_administrative_up(interface, 0);
    network_interface_clear_address(interface);
    route_remove_interface_routes(interface);
    dhcp_interface_removed(interface);
    addrconf_interface_removed(interface);
    resolver_interface_removed(interface);
    network_packet_queue_free_all(&interface->transmit_backlog);
    network_interface_changed(interface, NETWORK_CHANGE_REMOVED);
    device_remove(&interface->device);
    for (; position + 1 < interfaces_registered; position++) interfaces[position] = interfaces[position + 1];
    interfaces_registered--;
    kfree(interface);
}

void network_interface_unregister(network_interface_t *interface) {
    network_lock_acquire();
    interface_unregister(interface);
    network_lock_release();
}

void network_interface_set_receive_handler(network_receive_handler_t handler) { receive_handler = handler; }

void network_interface_receive(network_interface_t *interface, const uint8_t *frame, uint32_t length) {
    network_lock_assert_held();
    interface->statistics.receive_packets++;
    interface->statistics.receive_bytes += length;
    if (!(interface->administrative_flags & IFF_UP)) { interface->statistics.receive_dropped++; return; }
    if (receive_handler) receive_handler(interface, frame, length);
}

static void deferred_append(network_packet_t *packet) {
    uint64_t flags = spinlock_acquire_save(&deferred_lock);
    network_packet_queue_append(&deferred_frames, packet);
    spinlock_release_restore(&deferred_lock, flags);
    network_request_service();
}

void network_interface_receive_deferred(network_interface_t *interface, const uint8_t *frame, uint32_t length) {
    network_packet_t *packet = network_packet_allocate(0, length);
    if (!packet) { interface->statistics.receive_dropped++; return; }
    memory_copy(packet->data, frame, length);
    packet->interface_index = interface->index;
    deferred_append(packet);
}

static network_packet_t *deferred_take(void) {
    uint64_t flags = spinlock_acquire_save(&deferred_lock);
    network_packet_t *packet = network_packet_queue_take(&deferred_frames);
    spinlock_release_restore(&deferred_lock, flags);
    return packet;
}

int network_interface_process_deferred(void) {
    network_lock_assert_held();
    int processed = 0;
    network_packet_t *packet;
    while ((packet = deferred_take())) {
        network_interface_t *interface = network_interface_find(packet->interface_index);
        if (interface) network_interface_receive(interface, packet->data, packet->length);
        network_packet_free(packet);
        processed++;
    }
    return processed;
}

static void network_interface_flush_transmit(network_interface_t *interface);

int network_interface_transmit(network_interface_t *interface, network_packet_t *packet) {
    network_lock_assert_held();
    if (!network_interface_is_running(interface) || packet->length > interface->mtu + ETHERNET_HEADER_LENGTH) {
        interface->statistics.transmit_dropped++;
        network_packet_free(packet);
        return -1;
    }
    interface->statistics.transmit_packets++;
    interface->statistics.transmit_bytes += packet->length;
    if (interface->hardware_type == ARPHRD_LOOPBACK) {
        // Looped-back frames go through the deferred queue, so a send never recurses into the receive path.
        packet->interface_index = interface->index;
        deferred_append(packet);
        return 0;
    }
    // Frames keep their order: a frame waits behind an existing backlog, and a full ring queues it instead of dropping it.
    if (interface->transmit_backlog.count) network_interface_flush_transmit(interface);
    if (!interface->transmit_backlog.count && interface->operations->send(interface, packet->data, (uint16_t)packet->length) == 0) {
        network_packet_free(packet);
        return 0;
    }
    if (interface->transmit_backlog.count >= NETWORK_TRANSMIT_BACKLOG_MAXIMUM) {
        interface->statistics.transmit_dropped++;
        network_packet_free(packet);
        return -1;
    }
    network_packet_queue_append(&interface->transmit_backlog, packet);
    return 0;
}

static void network_interface_flush_transmit(network_interface_t *interface) {
    network_packet_t *packet;
    while ((packet = interface->transmit_backlog.head)) {
        if (interface->operations->send(interface, packet->data, (uint16_t)packet->length) < 0) return;
        network_packet_free(network_packet_queue_take(&interface->transmit_backlog));
    }
}

void network_interface_flush_transmit_all(void) {
    for (int position = 0; position < interfaces_registered; position++) {
        network_interface_t *interface = interfaces[position];
        if (!interface->transmit_backlog.count) continue;
        if (!network_interface_is_running(interface)) {
            interface->statistics.transmit_dropped += interface->transmit_backlog.count;
            network_packet_queue_free_all(&interface->transmit_backlog);
            continue;
        }
        network_interface_flush_transmit(interface);
    }
}

/* The polling flag stops re-entry when a driver's receive path ends in a send that polls again. */
static int network_interface_poll(network_interface_t *interface) {
    if (interface->polling || !interface->operations) return 0;
    interface->polling = 1;
    int handled = interface->operations->poll(interface, NETWORK_INTERFACE_POLL_BUDGET);
    interface->polling = 0;
    return handled;
}

int network_interface_poll_all(int *budget_exhausted) {
    int received = 0;
    *budget_exhausted = 0;
    for (int position = 0; position < interfaces_registered; position++) {
        int handled = network_interface_poll(interfaces[position]);
        if (handled == NETWORK_INTERFACE_POLL_BUDGET) *budget_exhausted = 1;
        received += handled;
    }
    return received;
}

void network_interface_refresh_links(void) {
    for (int position = 0; position < interfaces_registered; position++) {
        network_interface_t *interface = interfaces[position];
        if (!interface->operations) continue;
        int was_up = interface->link.up;
        interface->operations->read_link(interface, &interface->link);
        if (was_up == interface->link.up) continue;
        interface->carrier_changes++;
        serial_puts("[NET] "); serial_puts(interface->name);
        serial_puts(interface->link.up ? ": link up\n" : ": link down\n");
        network_interface_changed(interface, NETWORK_CHANGE_LINK);
    }
}

uint32_t network_interface_flags(const network_interface_t *interface) {
    uint32_t flags = interface->administrative_flags;
    if ((flags & IFF_UP) && interface->link.up) flags |= IFF_RUNNING | IFF_LOWER_UP;
    else if (interface->link.up) flags |= IFF_LOWER_UP;
    return flags;
}

int network_interface_is_running(const network_interface_t *interface) {
    return (interface->administrative_flags & IFF_UP) && interface->link.up;
}

void network_interface_set_administrative_up(network_interface_t *interface, int up) {
    network_lock_acquire();
    uint32_t flags = up ? interface->administrative_flags | IFF_UP : interface->administrative_flags & ~IFF_UP;
    if (flags != interface->administrative_flags) {
        interface->administrative_flags = flags;
        serial_puts("[NET] "); serial_puts(interface->name); serial_puts(up ? ": set up\n" : ": set down\n");
        network_interface_changed(interface, NETWORK_CHANGE_LINK);
    }
    network_lock_release();
}

int network_interface_set_up(network_interface_t *interface, int up) {
    if (interface->hardware_type == ARPHRD_LOOPBACK && !up) return -EINVAL;
    if (((interface->administrative_flags & IFF_UP) != 0) == (up != 0)) return 0;
    // A device that opens itself reports the result through network_interface_set_administrative_up, maybe from another thread.
    if (interface->operations && interface->operations->set_up) {
        uint32_t depth = network_lock_release_all();
        int result = interface->operations->set_up(interface, up);
        network_lock_reacquire(depth);
        return result;
    }
    network_interface_set_administrative_up(interface, up);
    return 0;
}

/* Linux NETDEV_CHANGEADDR: neighbours learn the new address (gratuitous ARP), IPv6 makes its MAC-derived addresses again. */
int network_interface_set_mac_address(network_interface_t *interface, const uint8_t mac_address[MAC_ADDRESS_LENGTH]) {
    static const uint8_t zero[MAC_ADDRESS_LENGTH];
    if (interface->hardware_type != ARPHRD_ETHER || !interface->operations->set_mac_address) return -EOPNOTSUPP;
    if ((mac_address[0] & 1) || !memory_compare(mac_address, zero, MAC_ADDRESS_LENGTH)) return -EADDRNOTAVAIL;   // is_valid_ether_addr
    if (!memory_compare(mac_address, interface->mac_address, MAC_ADDRESS_LENGTH)) return 0;
    int result = interface->operations->set_mac_address(interface, mac_address);
    if (result < 0) return result;
    memory_copy(interface->mac_address, mac_address, MAC_ADDRESS_LENGTH);
    serial_puts("[NET] "); serial_puts(interface->name); serial_puts(" MAC="); serial_put_mac_address(mac_address); serial_puts("\n");
    neighbour_flush_interface(interface);
    if (interface->has_address) neighbour_announce(interface);
    addrconf_hardware_address_changed(interface);
    network_interface_changed(interface, NETWORK_CHANGE_LINK);
    return 0;
}

int network_interface_set_mtu(network_interface_t *interface, uint32_t mtu) {
    uint32_t maximum = interface->hardware_type == ARPHRD_LOOPBACK ? LOOPBACK_MTU : ETHERNET_MTU;
    if (mtu < 68 || mtu > maximum) return -1;
    interface->mtu = mtu;
    network_interface_changed(interface, NETWORK_CHANGE_LINK);
    return 0;
}

static uint64_t lifetime_deadline(uint64_t now, uint32_t lifetime_seconds) {
    return lifetime_seconds ? now + (uint64_t)lifetime_seconds * 1000 : 0;
}

void network_interface_set_address(network_interface_t *interface, const network_address_request_t *request) {
    ip4_t address = request->address;
    uint8_t prefix_length = request->prefix_length;
    uint64_t now = network_milliseconds();
    int same = interface->has_address && interface->ipv4.address == address && interface->ipv4.prefix_length == prefix_length;
    if (interface->has_address && !same) network_interface_clear_address(interface);
    network_address_t *ipv4 = &interface->ipv4;
    if (!same) ipv4->created = now;
    ipv4->address = address;
    ipv4->prefix_length = prefix_length;
    ipv4->broadcast = prefix_length < 31 ? (address | ~ip4_prefix_mask(prefix_length)) : 0;
    ipv4->scope = 0;
    ipv4->flags = request->flags;
    ipv4->valid_until = lifetime_deadline(now, request->valid_lifetime);
    ipv4->preferred_until = lifetime_deadline(now, request->preferred_lifetime);
    ipv4->updated = now;
    interface->has_address = 1;
    if (!same) route_add_interface_routes(interface);
    network_interface_changed(interface, NETWORK_CHANGE_ADDRESS_ADDED);
}

void network_interface_clear_address(network_interface_t *interface) {
    if (!interface->has_address) return;
    route_remove_interface_routes(interface);
    network_interface_changed(interface, NETWORK_CHANGE_ADDRESS_REMOVED);
    interface->has_address = 0;
}

int network_interface_count(void) { return interfaces_registered; }

network_interface_t *network_interface_at(int position) {
    return (position >= 0 && position < interfaces_registered) ? interfaces[position] : NULL;
}

network_interface_t *network_interface_find(int index) {
    int position = position_of(index);
    return position < 0 ? NULL : interfaces[position];
}

network_interface_t *network_interface_find_by_name(const char *name) {
    for (int position = 0; position < interfaces_registered; position++) {
        const char *candidate = interfaces[position]->name;
        int character = 0;
        while (candidate[character] && candidate[character] == name[character]) character++;
        if (!candidate[character] && !name[character]) return interfaces[position];
    }
    return NULL;
}

network_interface_t *network_interface_find_by_address(ip4_t address) {
    for (int position = 0; position < interfaces_registered; position++)
        if (interfaces[position]->has_address && interfaces[position]->ipv4.address == address) return interfaces[position];
    return NULL;
}
