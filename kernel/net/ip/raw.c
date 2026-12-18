/* kernel/net/ip/raw.c — raw sockets: every matching socket gets a copy of each datagram of its protocol (see docs/kernel/network-stack.md, "IPv4, ARP and ICMP"). */
#include "raw.h"
#include "compatibility/linux/linux_uapi.h"
#include "mm/heap/heap.h"

#define RAW_DEFAULT_RECEIVE_BUFFER  212992
#define ICMPV6_CHECKSUM_OFFSET      2

static raw_socket_t *raw_sockets;

raw_socket_t *raw_socket_create(uint8_t protocol, int ipv6) {
    raw_socket_t *socket = kmalloc(sizeof(raw_socket_t));
    if (!socket) return NULL;
    memory_set(socket, 0, sizeof(raw_socket_t));
    socket->protocol = protocol;
    socket->ipv6 = ipv6;
    socket->checksum_offset = ipv6 && protocol == IP_PROTOCOL_ICMPV6 ? ICMPV6_CHECKSUM_OFFSET : -1;
    if (!ipv6) socket->local_address = socket->remote_address = ip6_from_ip4(IP4_ANY);
    socket->receive_buffer_limit = RAW_DEFAULT_RECEIVE_BUFFER;
    socket->next = raw_sockets;
    raw_sockets = socket;
    return socket;
}

void raw_socket_destroy(raw_socket_t *socket) {
    raw_socket_t **link = &raw_sockets;
    while (*link != socket) link = &(*link)->next;
    *link = socket->next;
    network_packet_queue_free_all(&socket->receive_queue);
    kfree(socket);
}

/* IP_HDRINCL: the caller built the IPv4 header; send the payload with its addresses and protocol. */
static int send_with_header(network_packet_t *packet, const ip_send_options_t *options) {
    if (packet->length < IPV4_HEADER_LENGTH) { network_packet_free(packet); return -EINVAL; }
    const ipv4_header_t *header = (const ipv4_header_t *)packet->data;
    uint32_t header_length = (uint32_t)(header->version_and_length & 0xF) * 4;
    if (header_length < IPV4_HEADER_LENGTH || header_length > packet->length) { network_packet_free(packet); return -EINVAL; }
    ipv4_flow_t flow = { header->source, header->destination, header->protocol };
    network_packet_pull(packet, header_length);
    return ipv4_send(packet, &flow, options);
}

/* RFC 3542 3.1: the kernel fills the ICMPv6 checksum (and the IPV6_CHECKSUM field of other protocols). */
static int fill_checksum(const raw_socket_t *socket, network_packet_t *packet, ip_flow_t *flow) {
    if (socket->checksum_offset < 0) return 0;
    uint32_t offset = (uint32_t)socket->checksum_offset;
    if (offset + 2 > packet->length) return -EINVAL;
    if (ip6_is_unspecified(&flow->source)) {
        int result = ip_route_source(&flow->destination, NULL, &flow->source, NULL);
        if (result < 0) return result;
    }
    packet->data[offset] = packet->data[offset + 1] = 0;
    uint16_t checksum = transport_checksum(flow, packet->data, packet->length);
    memory_copy(packet->data + offset, &checksum, sizeof(checksum));
    return 0;
}

int raw_socket_send(raw_socket_t *socket, network_packet_t *packet, const ip6_t *destination, const ip_send_options_t *options) {
    if (!destination) destination = &socket->remote_address;
    if (ip6_is_any(destination)) { network_packet_free(packet); return -EDESTADDRREQ; }
    if (!socket->ipv6 && socket->header_included) return send_with_header(packet, options);
    ip_flow_t flow = { ip6_is_any(&socket->local_address) ? ip6_unspecified() : socket->local_address, *destination, socket->protocol };
    if (!socket->ipv6 && ip6_is_unspecified(&flow.source)) flow.source = ip6_from_ip4(IP4_ANY);
    int result = socket->ipv6 ? fill_checksum(socket, packet, &flow) : 0;
    if (result < 0) { network_packet_free(packet); return result; }
    return ip_send(packet, &flow, options);
}

static int filtered(const raw_socket_t *socket, const ip_receive_information_t *information, const uint8_t *payload, uint32_t length) {
    if (!length) return 0;
    if (information->ipv4) return information->protocol == IP_PROTOCOL_ICMP && *payload < 32 && (socket->icmp_filter & (1u << *payload));
    return information->protocol == IP_PROTOCOL_ICMPV6 && (socket->icmpv6_filter[*payload >> 5] & (1u << (*payload & 31)));
}

static network_packet_t *datagram_copy(const raw_socket_t *socket, const ip_receive_information_t *information, const uint8_t *payload,
                                       uint32_t length) {
    uint32_t header_length = socket->ipv6 ? 0 : information->ipv4->header_length;
    network_packet_t *copy = network_packet_allocate(0, header_length + length);
    if (!copy) return NULL;
    if (header_length) memory_copy(copy->data, information->ipv4->header, header_length);
    memory_copy(copy->data + header_length, payload, length);
    if (header_length) ((ipv4_header_t *)copy->data)->total_length = htons((uint16_t)copy->length);
    copy->source_address = information->source;
    copy->destination_address = information->destination;
    copy->interface_index = information->interface->index;
    return copy;
}

int raw_receive(const ip_receive_information_t *information, const uint8_t *payload, uint32_t length) {
    int delivered = 0;
    for (raw_socket_t *socket = raw_sockets; socket; socket = socket->next) {
        if (socket->protocol != information->protocol || socket->ipv6 != (information->ipv6 != NULL)) continue;
        if (!ip6_is_any(&socket->local_address) && !ip6_equal(&socket->local_address, &information->destination)) continue;
        if (!ip6_is_any(&socket->remote_address) && !ip6_equal(&socket->remote_address, &information->source)) continue;
        if (filtered(socket, information, payload, length)) continue;
        if (socket->receive_queue.bytes + length > socket->receive_buffer_limit) continue;
        network_packet_t *copy = datagram_copy(socket, information, payload, length);
        if (!copy) continue;
        network_packet_queue_append(&socket->receive_queue, copy);
        network_socket_wakeup(socket->wait_queue);
        delivered++;
    }
    return delivered;
}
