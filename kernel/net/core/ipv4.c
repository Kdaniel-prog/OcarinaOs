/* kernel/net/core/ipv4.c — IPv4 (RFC 791, RFC 1122): validation, local delivery, reassembly (RFC 815), routing and fragmentation (see docs/drivers/network.md, "IPv4"). */
#include "ipv4.h"
#include "icmp.h"
#include "raw.h"
#include "route.h"
#include "neighbour.h"
#include "network_timer.h"
#include "udp/udp.h"
#include "tcp/tcp.h"
#include "linux/linux_uapi.h"
#include "../../kernel/mm/heap.h"

#define FRAGMENT_MORE              0x2000
#define FRAGMENT_DONT              0x4000
#define FRAGMENT_OFFSET_MASK       0x1FFF
#define FRAGMENT_TIMEOUT           30000
#define FRAGMENT_QUEUES_MAXIMUM    64
#define FRAGMENT_MEMORY_MAXIMUM    (256 * 1024)
#define FRAGMENT_SAVED_HEADER      (60 + 8)

ipv4_drop_counters_t ipv4_drops;
static uint16_t next_identification;

typedef struct fragment_queue {
    struct fragment_queue *next;
    ip4_t             source, destination;
    uint16_t          identification;
    uint8_t           protocol;
    int               interface_index;
    network_packet_t *fragments;          /* sorted by offset; packet->sequence = byte offset */
    uint32_t          total_length;       /* payload bytes, known once the last fragment arrived */
    uint32_t          received_bytes;
    uint32_t          first_header_length;
    uint8_t           first_header[FRAGMENT_SAVED_HEADER];   /* header + 8 bytes of the first fragment, for ICMP */
    network_timer_t   timer;
} fragment_queue_t;

static fragment_queue_t *fragment_queues;
static int fragment_queue_count;
static uint32_t fragment_memory;

int ipv4_address_is_local(ip4_t address) {
    return ip4_is_loopback(address) || network_interface_find_by_address(address) != NULL;
}

int ipv4_address_is_broadcast(ip4_t address) {
    if (address == IP4_BROADCAST) return 1;
    for (int position = 0; position < network_interface_count(); position++) {
        const network_interface_t *interface = network_interface_at(position);
        if (interface->has_address && interface->ipv4.broadcast == address) return 1;
    }
    return 0;
}

static void deliver(const ipv4_receive_information_t *information, const uint8_t *payload, uint32_t length) {
    switch (information->protocol) {
    case IP_PROTOCOL_ICMP: raw_receive(information, payload, length); icmp_receive(information, payload, length); break;
    case IP_PROTOCOL_UDP:  udp_receive(information, payload, length); break;
    case IP_PROTOCOL_TCP:  tcp_receive(information, payload, length); break;
    default:
        if (!raw_receive(information, payload, length) && !information->broadcast)
            icmp_send_error(information, ICMP_DESTINATION_UNREACHABLE, ICMP_PROTOCOL_UNREACHABLE, 0);
    }
}

static void fragment_queue_free(fragment_queue_t *queue) {
    fragment_queue_t **link = &fragment_queues;
    while (*link != queue) link = &(*link)->next;
    *link = queue->next;
    network_timer_cancel(&queue->timer);
    while (queue->fragments) {
        network_packet_t *fragment = queue->fragments;
        queue->fragments = fragment->next;
        fragment_memory -= fragment->length;
        network_packet_free(fragment);
    }
    fragment_queue_count--;
    kfree(queue);
}

static void fragment_timer_expired(network_timer_t *timer) {
    fragment_queue_t *queue = NETWORK_CONTAINER(timer, fragment_queue_t, timer);
    ipv4_drops.reassembly_failed++;
    network_interface_t *interface = network_interface_find(queue->interface_index);
    if (queue->first_header_length && interface) {
        // RFC 792: time exceeded (fragment reassembly) when the first fragment had arrived.
        const ipv4_header_t *header = (const ipv4_header_t *)queue->first_header;
        ipv4_receive_information_t information = {
            .interface = interface, .source = header->source, .destination = header->destination,
            .protocol = header->protocol, .header = queue->first_header,
            .header_length = (uint32_t)(header->version_and_length & 0xF) * 4, .datagram_length = queue->first_header_length,
        };
        icmp_send_error(&information, ICMP_TIME_EXCEEDED, ICMP_FRAGMENT_REASSEMBLY_TIME_EXCEEDED, 0);
    }
    fragment_queue_free(queue);
}

static fragment_queue_t *fragment_queue_find(const ipv4_header_t *header, network_interface_t *interface) {
    for (fragment_queue_t *queue = fragment_queues; queue; queue = queue->next)
        if (queue->source == header->source && queue->destination == header->destination &&
            queue->identification == header->identification && queue->protocol == header->protocol) return queue;
    if (fragment_queue_count >= FRAGMENT_QUEUES_MAXIMUM) return NULL;
    fragment_queue_t *queue = kmalloc(sizeof(fragment_queue_t));
    if (!queue) return NULL;
    memory_set(queue, 0, sizeof(fragment_queue_t));
    queue->source = header->source;
    queue->destination = header->destination;
    queue->identification = header->identification;
    queue->protocol = header->protocol;
    queue->interface_index = interface->index;
    network_timer_initialize(&queue->timer, fragment_timer_expired);
    network_timer_arm_in(&queue->timer, FRAGMENT_TIMEOUT);
    queue->next = fragment_queues;
    fragment_queues = queue;
    fragment_queue_count++;
    return queue;
}

/* One received fragment: its IPv4 header and its payload at byte offset in the datagram. */
typedef struct {
    const uint8_t *header;
    uint32_t       header_length;
    const uint8_t *payload;
    uint32_t       length;
    uint32_t       offset;
    int            more;
} fragment_t;

/* Returns the reassembled payload when the datagram is complete (the caller frees it), NULL otherwise. */
static network_packet_t *fragment_insert(fragment_queue_t *queue, const fragment_t *incoming) {
    const uint8_t *header = incoming->header, *payload = incoming->payload;
    uint32_t header_length = incoming->header_length, length = incoming->length, offset = incoming->offset;
    int more = incoming->more;
    if (!more) {
        if (queue->total_length && queue->total_length != offset + length) return NULL;
        queue->total_length = offset + length;
    }
    network_packet_t **link = &queue->fragments;
    while (*link && (*link)->sequence < offset) link = &(*link)->next;
    network_packet_t *previous = NULL;
    for (network_packet_t *fragment = queue->fragments; fragment && fragment != *link; fragment = fragment->next) previous = fragment;
    if (*link && (*link)->sequence == offset && (*link)->length == length) return NULL;   // exact duplicate
    int overlaps = (*link && offset + length > (*link)->sequence) || (previous && previous->sequence + previous->length > offset) ||
                   (queue->total_length && offset + length > queue->total_length);
    if (overlaps || fragment_memory + length > FRAGMENT_MEMORY_MAXIMUM) {
        // Overlapping fragments are an attack pattern; Linux drops the whole queue too.
        ipv4_drops.reassembly_failed++;
        fragment_queue_free(queue);
        return NULL;
    }
    network_packet_t *fragment = network_packet_allocate(0, length);
    if (!fragment) return NULL;
    memory_copy(fragment->data, payload, length);
    fragment->sequence = offset;
    fragment->next = *link;
    *link = fragment;
    fragment_memory += length;
    queue->received_bytes += length;
    if (offset == 0) {
        queue->first_header_length = header_length + (length < 8 ? length : 8);
        memory_copy(queue->first_header, header, header_length);
        memory_copy(queue->first_header + header_length, payload, queue->first_header_length - header_length);
    }
    if (!queue->total_length || queue->received_bytes != queue->total_length) return NULL;
    network_packet_t *whole = network_packet_allocate(0, queue->total_length);
    if (whole) for (network_packet_t *part = queue->fragments; part; part = part->next)
        memory_copy(whole->data + part->sequence, part->data, part->length);
    return whole;
}

static int destination_accepted(network_interface_t *interface, ip4_t destination, uint8_t protocol, int *broadcast) {
    *broadcast = 0;
    if (interface->hardware_type == ARPHRD_LOOPBACK) return 1;
    if (destination == IP4_BROADCAST) { *broadcast = 1; return 1; }
    if (!interface->has_address) return protocol == IP_PROTOCOL_UDP;   // a DHCP offer before the address is set
    if (interface->ipv4.broadcast && destination == interface->ipv4.broadcast) { *broadcast = 1; return 1; }
    return destination == interface->ipv4.address || network_interface_find_by_address(destination) != NULL;
}

void ipv4_receive(network_interface_t *interface, const uint8_t *datagram, uint32_t length) {
    if (length < IPV4_HEADER_LENGTH) { ipv4_drops.truncated++; interface->statistics.receive_errors++; return; }
    const ipv4_header_t *header = (const ipv4_header_t *)datagram;
    uint32_t header_length = (uint32_t)(header->version_and_length & 0xF) * 4;
    uint32_t total_length = ntohs(header->total_length);
    if ((header->version_and_length >> 4) != 4 || header_length < IPV4_HEADER_LENGTH || total_length < header_length) {
        ipv4_drops.bad_header++; interface->statistics.receive_errors++; return;
    }
    if (total_length > length || header_length > length) { ipv4_drops.truncated++; interface->statistics.receive_errors++; return; }
    if (interface->hardware_type != ARPHRD_LOOPBACK && internet_checksum(datagram, header_length) != 0) {
        ipv4_drops.bad_checksum++; interface->statistics.receive_errors++; return;
    }
    if (header->source == IP4_BROADCAST || ip4_is_multicast(header->source) ||
        (ip4_is_loopback(header->source) && interface->hardware_type != ARPHRD_LOOPBACK)) {
        ipv4_drops.bad_header++; return;
    }
    ipv4_receive_information_t information = {
        .interface = interface, .source = header->source, .destination = header->destination, .protocol = header->protocol,
        .header = datagram, .header_length = header_length, .datagram_length = total_length,
    };
    if (!destination_accepted(interface, header->destination, header->protocol, &information.broadcast)) {
        ipv4_drops.not_for_us++; return;
    }
    const uint8_t *payload = datagram + header_length;
    uint32_t payload_length = total_length - header_length;
    uint16_t fragment = ntohs(header->fragment);
    if (!(fragment & (FRAGMENT_MORE | FRAGMENT_OFFSET_MASK))) { deliver(&information, payload, payload_length); return; }
    uint32_t offset = (uint32_t)(fragment & FRAGMENT_OFFSET_MASK) * 8;
    int more = (fragment & FRAGMENT_MORE) != 0;
    if ((more && (payload_length == 0 || payload_length % 8)) || offset + payload_length > IPV4_MAXIMUM_LENGTH - header_length) {
        ipv4_drops.reassembly_failed++; return;
    }
    fragment_queue_t *queue = fragment_queue_find(header, interface);
    if (!queue) { ipv4_drops.reassembly_failed++; return; }
    fragment_t incoming = { datagram, header_length, payload, payload_length, offset, more };
    network_packet_t *whole = fragment_insert(queue, &incoming);
    if (!whole) return;
    uint8_t first_header[60];
    memory_copy(first_header, queue->first_header, header_length);
    fragment_queue_free(queue);
    information.header = first_header;
    information.datagram_length = header_length + whole->length;
    deliver(&information, whole->data, whole->length);
    network_packet_free(whole);
}

int ipv4_route_source(ip4_t destination, network_interface_t *interface, ip4_t *source, uint32_t *mtu) {
    route_result_t route;
    if (interface) {
        route.interface = interface;
        route.source = interface->has_address ? interface->ipv4.address : IP4_ANY;
    } else {
        int result = route_lookup(destination, &route);
        if (result < 0) return result;
    }
    *source = route.source;
    if (mtu) *mtu = route_path_mtu(destination, route.interface);
    return 0;
}

/* Prepends the template header with this datagram's length and fragment field. */
static void push_header(network_packet_t *packet, const ipv4_header_t *template, uint16_t fragment) {
    ipv4_header_t *header = (ipv4_header_t *)network_packet_push(packet, IPV4_HEADER_LENGTH);
    *header = *template;
    header->total_length = htons((uint16_t)packet->length);
    header->fragment = htons(fragment);
    header->checksum = internet_checksum(header, IPV4_HEADER_LENGTH);
}

int ipv4_send(network_packet_t *packet, const ipv4_flow_t *flow, const ipv4_send_options_t *options) {
    ip4_t destination = flow->destination;
    route_result_t route;
    if (options && options->interface) {
        // A forced interface still uses its gateway for destinations that are not on the link.
        route_result_t routed;
        route.interface = options->interface;
        route.next_hop = destination;
        route.source = options->interface->has_address ? options->interface->ipv4.address : IP4_ANY;
        if (destination != IP4_BROADCAST && route_lookup(destination, &routed) == 0 && routed.interface == route.interface)
            route.next_hop = routed.next_hop;
    } else if (route_lookup(destination, &route) < 0) {
        network_packet_free(packet);
        return -ENETUNREACH;
    }
    if (!network_interface_is_running(route.interface)) { network_packet_free(packet); return -ENETDOWN; }
    ipv4_header_t template = {
        .version_and_length = 0x45, .type_of_service = options ? options->type_of_service : 0,
        .identification = htons(next_identification++),
        .time_to_live = options && options->time_to_live ? options->time_to_live : IPV4_DEFAULT_TTL,
        .protocol = flow->protocol, .source = flow->source ? flow->source : route.source, .destination = destination,
    };
    uint32_t mtu = route_path_mtu(destination, route.interface);
    int dont_fragment = options && options->dont_fragment;
    if (packet->length + IPV4_HEADER_LENGTH <= mtu) {
        push_header(packet, &template, dont_fragment ? FRAGMENT_DONT : 0);
        neighbour_output(route.interface, route.next_hop, packet);
        return 0;
    }
    if (dont_fragment || packet->length + IPV4_HEADER_LENGTH > IPV4_MAXIMUM_LENGTH) { network_packet_free(packet); return -EMSGSIZE; }
    uint32_t piece_size = (mtu - IPV4_HEADER_LENGTH) & ~7u;
    for (uint32_t offset = 0; offset < packet->length; offset += piece_size) {
        uint32_t piece = packet->length - offset < piece_size ? packet->length - offset : piece_size;
        network_packet_t *fragment = network_packet_allocate(ETHERNET_HEADER_LENGTH + IPV4_HEADER_LENGTH, piece);
        if (!fragment) break;
        memory_copy(fragment->data, packet->data + offset, piece);
        uint16_t flags = (uint16_t)((offset / 8) | (offset + piece < packet->length ? FRAGMENT_MORE : 0));
        push_header(fragment, &template, flags);
        neighbour_output(route.interface, route.next_hop, fragment);
    }
    network_packet_free(packet);
    return 0;
}
