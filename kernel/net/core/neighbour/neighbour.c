/* kernel/net/core/neighbour/neighbour.c — the neighbour cache of ARP (RFC 826) and NDP (RFC 4861) with RFC 4861 states (see docs/kernel/network-stack.md). */
#include "neighbour.h"
#include "net/core/network_timer.h"
#include "net/ipv6/icmpv6/ndp.h"
#include "hal/platform/serial.h"
#include "mm/heap/heap.h"

#define NEIGHBOUR_BUCKETS            32
#define NEIGHBOUR_MAXIMUM            256
#define NEIGHBOUR_PENDING_MAXIMUM    3
#define NEIGHBOUR_PROBES             3
#define NEIGHBOUR_RETRANSMIT_TIME    1000
#define NEIGHBOUR_REACHABLE_TIME     30000
#define NEIGHBOUR_STALE_LIFETIME     60000
#define ARP_HARDWARE_ETHERNET        1
#define ARP_OPERATION_REQUEST        1
#define ARP_OPERATION_REPLY          2

typedef enum { NEIGHBOUR_INCOMPLETE, NEIGHBOUR_REACHABLE, NEIGHBOUR_STALE, NEIGHBOUR_PROBE } neighbour_state_t;

typedef struct neighbour {
    struct neighbour       *next;
    ip6_t                   address;    // IPv4 mapped: resolved with ARP, else with NDP
    int                     interface_index;
    uint8_t                 mac_address[MAC_ADDRESS_LENGTH];
    neighbour_state_t       state;
    int                     probes;
    network_timer_t         timer;
    network_packet_queue_t  pending;
} neighbour_t;

typedef struct __attribute__((packed)) {
    uint16_t hardware_type;
    uint16_t protocol_type;
    uint8_t  hardware_length;
    uint8_t  protocol_length;
    uint16_t operation;
    uint8_t  sender_mac[MAC_ADDRESS_LENGTH];
    ip4_t    sender_ip;
    uint8_t  target_mac[MAC_ADDRESS_LENGTH];
    ip4_t    target_ip;
} arp_packet_t;

static neighbour_t *buckets[NEIGHBOUR_BUCKETS];
static int neighbour_count;
static const uint8_t broadcast_mac[MAC_ADDRESS_LENGTH] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
static const uint8_t unknown_mac[MAC_ADDRESS_LENGTH] = { 0 };

static uint32_t bucket_of(const ip6_t *address) {
    uint32_t folded = address->words[0] ^ address->words[1] ^ address->words[2] ^ address->words[3];
    return (folded * 2654435761u) >> 27;
}

static neighbour_t *neighbour_find(network_interface_t *interface, const ip6_t *address) {
    for (neighbour_t *entry = buckets[bucket_of(address)]; entry; entry = entry->next)
        if (ip6_equal(&entry->address, address) && entry->interface_index == interface->index) return entry;
    return NULL;
}

static void neighbour_delete(neighbour_t *entry) {
    neighbour_t **link = &buckets[bucket_of(&entry->address)];
    while (*link != entry) link = &(*link)->next;
    *link = entry->next;
    network_timer_cancel(&entry->timer);
    network_interface_t *interface = network_interface_find(entry->interface_index);
    if (interface) interface->statistics.transmit_dropped += entry->pending.count;
    network_packet_queue_free_all(&entry->pending);
    kfree(entry);
    neighbour_count--;
}

static ip4_t interface_address(const network_interface_t *interface) {
    return interface->has_address ? interface->ipv4.address : IP4_ANY;
}

/* Linux arp_send: requests carry an all-zero target hardware address, replies go to the asking host. */
static void arp_send(network_interface_t *interface, uint16_t operation, const uint8_t destination_mac[MAC_ADDRESS_LENGTH],
                     ip4_t target_ip) {
    const uint8_t *target_mac = operation == ARP_OPERATION_REPLY ? destination_mac : unknown_mac;
    network_packet_t *packet = network_packet_allocate(0, ETHERNET_HEADER_LENGTH + sizeof(arp_packet_t));
    if (!packet) return;
    ethernet_header_t *ethernet = (ethernet_header_t *)packet->data;
    arp_packet_t *arp = (arp_packet_t *)(packet->data + ETHERNET_HEADER_LENGTH);
    memory_copy(ethernet->destination, destination_mac, MAC_ADDRESS_LENGTH);
    memory_copy(ethernet->source, interface->mac_address, MAC_ADDRESS_LENGTH);
    ethernet->type = htons(ETHERNET_TYPE_ARP);
    arp->hardware_type = htons(ARP_HARDWARE_ETHERNET);
    arp->protocol_type = htons(ETHERNET_TYPE_IP4);
    arp->hardware_length = MAC_ADDRESS_LENGTH;
    arp->protocol_length = sizeof(ip4_t);
    arp->operation = htons(operation);
    memory_copy(arp->sender_mac, interface->mac_address, MAC_ADDRESS_LENGTH);
    arp->sender_ip = interface_address(interface);
    memory_copy(arp->target_mac, target_mac, MAC_ADDRESS_LENGTH);
    arp->target_ip = target_ip;
    network_interface_transmit(interface, packet);
}

static void send_with_mac(network_interface_t *interface, const uint8_t mac_address[MAC_ADDRESS_LENGTH], network_packet_t *packet,
                          uint16_t ethernet_type) {
    ethernet_header_t *ethernet = (ethernet_header_t *)network_packet_push(packet, ETHERNET_HEADER_LENGTH);
    memory_copy(ethernet->destination, mac_address, MAC_ADDRESS_LENGTH);
    memory_copy(ethernet->source, interface->mac_address, MAC_ADDRESS_LENGTH);
    ethernet->type = htons(ethernet_type);
    network_interface_transmit(interface, packet);
}

static uint16_t ethernet_type_of(const neighbour_t *entry) {
    return ip6_is_v4_mapped(&entry->address) ? ETHERNET_TYPE_IP4 : ETHERNET_TYPE_IP6;
}

/* ARP asks by broadcast; NDP asks the solicited-node group (RFC 4861 7.2.2), both ask the known MAC when probing. */
static void neighbour_probe(neighbour_t *entry, network_interface_t *interface) {
    int incomplete = entry->state == NEIGHBOUR_INCOMPLETE;
    if (ip6_is_v4_mapped(&entry->address))
        arp_send(interface, ARP_OPERATION_REQUEST, incomplete ? broadcast_mac : entry->mac_address, ip6_to_ip4(&entry->address));
    else
        ndp_send_neighbour_solicitation(interface, &entry->address, incomplete ? NULL : entry->mac_address);
    entry->probes++;
    network_timer_arm_in(&entry->timer, NEIGHBOUR_RETRANSMIT_TIME);
}

static void neighbour_timer_expired(network_timer_t *timer) {
    neighbour_t *entry = NETWORK_CONTAINER(timer, neighbour_t, timer);
    network_interface_t *interface = network_interface_find(entry->interface_index);
    switch (entry->state) {
    case NEIGHBOUR_INCOMPLETE:
    case NEIGHBOUR_PROBE:
        if (entry->probes < NEIGHBOUR_PROBES && interface) neighbour_probe(entry, interface);
        else neighbour_delete(entry);
        break;
    case NEIGHBOUR_REACHABLE:
        entry->state = NEIGHBOUR_STALE;
        network_timer_arm_in(&entry->timer, NEIGHBOUR_STALE_LIFETIME);
        break;
    case NEIGHBOUR_STALE:
        neighbour_delete(entry);
        break;
    }
}

static neighbour_t *neighbour_create(network_interface_t *interface, const ip6_t *address) {
    if (neighbour_count >= NEIGHBOUR_MAXIMUM) return NULL;
    neighbour_t *entry = kmalloc(sizeof(neighbour_t));
    if (!entry) return NULL;
    memory_set(entry, 0, sizeof(neighbour_t));
    entry->address = *address;
    entry->interface_index = interface->index;
    network_timer_initialize(&entry->timer, neighbour_timer_expired);
    uint32_t bucket = bucket_of(address);
    entry->next = buckets[bucket];
    buckets[bucket] = entry;
    neighbour_count++;
    return entry;
}

static void neighbour_confirm(neighbour_t *entry, network_interface_t *interface, const uint8_t mac_address[MAC_ADDRESS_LENGTH],
                              neighbour_state_t state) {
    memory_copy(entry->mac_address, mac_address, MAC_ADDRESS_LENGTH);
    entry->state = state;
    entry->probes = 0;
    network_timer_arm_in(&entry->timer, state == NEIGHBOUR_REACHABLE ? NEIGHBOUR_REACHABLE_TIME : NEIGHBOUR_STALE_LIFETIME);
    network_packet_t *packet;
    while ((packet = network_packet_queue_take(&entry->pending))) send_with_mac(interface, entry->mac_address, packet, ethernet_type_of(entry));
}

/* Queues the packet until the address resolves (at most NEIGHBOUR_PENDING_MAXIMUM wait), or sends it to the known MAC. */
static void resolve_and_send(network_interface_t *interface, const ip6_t *next_hop, network_packet_t *packet) {
    neighbour_t *entry = neighbour_find(interface, next_hop);
    if (!entry) {
        entry = neighbour_create(interface, next_hop);
        if (!entry) { interface->statistics.transmit_dropped++; network_packet_free(packet); return; }
        entry->state = NEIGHBOUR_INCOMPLETE;
        neighbour_probe(entry, interface);
    }
    if (entry->state == NEIGHBOUR_INCOMPLETE) {
        if (entry->pending.count >= NEIGHBOUR_PENDING_MAXIMUM) {
            network_packet_free(network_packet_queue_take(&entry->pending));
            interface->statistics.transmit_dropped++;
        }
        network_packet_queue_append(&entry->pending, packet);
        return;
    }
    send_with_mac(interface, entry->mac_address, packet, ethernet_type_of(entry));
    if (entry->state == NEIGHBOUR_STALE) {
        entry->state = NEIGHBOUR_PROBE;
        entry->probes = 0;
        neighbour_probe(entry, interface);
    }
}

void neighbour_output_ipv4(network_interface_t *interface, ip4_t next_hop, network_packet_t *packet) {
    int broadcast = next_hop == IP4_BROADCAST ||
                    (interface->has_address && interface->ipv4.broadcast && next_hop == interface->ipv4.broadcast);
    if (broadcast || interface->hardware_type == ARPHRD_LOOPBACK) { send_with_mac(interface, broadcast_mac, packet, ETHERNET_TYPE_IP4); return; }
    ip6_t mapped = ip6_from_ip4(next_hop);
    resolve_and_send(interface, &mapped, packet);
}

void neighbour_output_ipv6(network_interface_t *interface, const ip6_t *next_hop, network_packet_t *packet) {
    if (interface->hardware_type == ARPHRD_LOOPBACK) { send_with_mac(interface, broadcast_mac, packet, ETHERNET_TYPE_IP6); return; }
    if (ip6_is_multicast(next_hop)) {
        // RFC 2464 7: 33:33 followed by the last four bytes of the group.
        uint8_t group_mac[MAC_ADDRESS_LENGTH] = { 0x33, 0x33, next_hop->bytes[12], next_hop->bytes[13], next_hop->bytes[14], next_hop->bytes[15] };
        send_with_mac(interface, group_mac, packet, ETHERNET_TYPE_IP6);
        return;
    }
    resolve_and_send(interface, next_hop, packet);
}

/* RFC 4861 7.2.5 (advertisements) and 7.3.3 (solicitations and router messages carrying a link-layer address). */
void neighbour_ndp_update(network_interface_t *interface, const ip6_t *address, const uint8_t mac_address[MAC_ADDRESS_LENGTH], uint32_t flags) {
    neighbour_t *entry = neighbour_find(interface, address);
    if (!entry) {
        if (!(flags & NEIGHBOUR_UPDATE_CREATE) || !(entry = neighbour_create(interface, address))) return;
        neighbour_confirm(entry, interface, mac_address, NEIGHBOUR_STALE);
        return;
    }
    int changed = memory_compare(entry->mac_address, mac_address, MAC_ADDRESS_LENGTH) != 0;
    int solicited = (flags & NEIGHBOUR_UPDATE_SOLICITED) != 0;
    if (entry->state == NEIGHBOUR_INCOMPLETE) {
        neighbour_confirm(entry, interface, mac_address, solicited ? NEIGHBOUR_REACHABLE : NEIGHBOUR_STALE);
        return;
    }
    if (!(flags & (NEIGHBOUR_UPDATE_OVERRIDE | NEIGHBOUR_UPDATE_CREATE)) && changed) {
        if (entry->state == NEIGHBOUR_REACHABLE) { entry->state = NEIGHBOUR_STALE; network_timer_arm_in(&entry->timer, NEIGHBOUR_STALE_LIFETIME); }
        return;
    }
    if (solicited) neighbour_confirm(entry, interface, mac_address, NEIGHBOUR_REACHABLE);
    else if (changed) neighbour_confirm(entry, interface, mac_address, NEIGHBOUR_STALE);
}

static int mac_is_unicast(const uint8_t mac_address[MAC_ADDRESS_LENGTH]) { return !(mac_address[0] & 1); }

void neighbour_arp_receive(network_interface_t *interface, const uint8_t *frame, uint32_t length) {
    if (length < ETHERNET_HEADER_LENGTH + sizeof(arp_packet_t)) return;
    const arp_packet_t *arp = (const arp_packet_t *)(frame + ETHERNET_HEADER_LENGTH);
    if (ntohs(arp->hardware_type) != ARP_HARDWARE_ETHERNET || ntohs(arp->protocol_type) != ETHERNET_TYPE_IP4 ||
        arp->hardware_length != MAC_ADDRESS_LENGTH || arp->protocol_length != sizeof(ip4_t)) return;
    uint16_t operation = ntohs(arp->operation);
    if (!mac_is_unicast(arp->sender_mac) || arp->sender_ip == IP4_ANY || arp->sender_ip == IP4_BROADCAST ||
        ip4_is_multicast(arp->sender_ip)) return;
    int for_us = interface->has_address && arp->target_ip == interface->ipv4.address;
    ip6_t sender = ip6_from_ip4(arp->sender_ip);
    neighbour_t *entry = neighbour_find(interface, &sender);
    if (!entry && for_us) entry = neighbour_create(interface, &sender);
    if (entry) {
        int unchanged = entry->state == NEIGHBOUR_REACHABLE && !memory_compare(entry->mac_address, arp->sender_mac, MAC_ADDRESS_LENGTH);
        neighbour_confirm(entry, interface, arp->sender_mac,
                          operation == ARP_OPERATION_REPLY || unchanged ? NEIGHBOUR_REACHABLE : NEIGHBOUR_STALE);
    }
    if (operation == ARP_OPERATION_REQUEST && for_us)
        arp_send(interface, ARP_OPERATION_REPLY, arp->sender_mac, arp->sender_ip);
}

void neighbour_announce(network_interface_t *interface) {
    if (interface->hardware_type == ARPHRD_ETHER && interface->has_address && network_interface_is_running(interface))
        arp_send(interface, ARP_OPERATION_REQUEST, broadcast_mac, interface->ipv4.address);
}

void neighbour_flush_interface(network_interface_t *interface) {
    for (int bucket = 0; bucket < NEIGHBOUR_BUCKETS; bucket++) {
        neighbour_t *entry = buckets[bucket];
        while (entry) {
            neighbour_t *next = entry->next;
            if (entry->interface_index == interface->index) neighbour_delete(entry);
            entry = next;
        }
    }
}
