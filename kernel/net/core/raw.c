/* kernel/net/core/raw.c — raw IPv4 sockets: every matching socket gets a copy of each datagram of its protocol (see docs/drivers/network.md, "Raw sockets"). */
#include "raw.h"
#include "linux/linux_uapi.h"
#include "../../kernel/mm/heap.h"

#define RAW_DEFAULT_RECEIVE_BUFFER  212992

static raw_socket_t *raw_sockets;

raw_socket_t *raw_socket_create(uint8_t protocol) {
    raw_socket_t *socket = kmalloc(sizeof(raw_socket_t));
    if (!socket) return NULL;
    memory_set(socket, 0, sizeof(raw_socket_t));
    socket->protocol = protocol;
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

int raw_socket_send(raw_socket_t *socket, network_packet_t *packet, ip4_t destination, const ipv4_send_options_t *options) {
    if (!destination) destination = socket->remote_address;
    if (!destination) { network_packet_free(packet); return -EDESTADDRREQ; }
    if (!socket->header_included) return ipv4_send(packet, &(ipv4_flow_t){ socket->local_address, destination, socket->protocol }, options);
    if (packet->length < IPV4_HEADER_LENGTH) { network_packet_free(packet); return -EINVAL; }
    // IP_HDRINCL: the caller built the header; send the payload with its addresses and protocol.
    const ipv4_header_t *header = (const ipv4_header_t *)packet->data;
    uint32_t header_length = (uint32_t)(header->version_and_length & 0xF) * 4;
    if (header_length < IPV4_HEADER_LENGTH || header_length > packet->length) { network_packet_free(packet); return -EINVAL; }
    ip4_t source = header->source, header_destination = header->destination;
    uint8_t protocol = header->protocol;
    network_packet_pull(packet, header_length);
    return ipv4_send(packet, &(ipv4_flow_t){ source, header_destination, protocol }, options);
}

int raw_receive(const ipv4_receive_information_t *information, const uint8_t *payload, uint32_t length) {
    int delivered = 0;
    for (raw_socket_t *socket = raw_sockets; socket; socket = socket->next) {
        if (socket->protocol != information->protocol) continue;
        if (socket->local_address && socket->local_address != information->destination) continue;
        if (socket->remote_address && socket->remote_address != information->source) continue;
        if (information->protocol == IP_PROTOCOL_ICMP && length && *payload < 32 && (socket->icmp_filter & (1u << *payload))) continue;
        if (socket->receive_queue.bytes + length > socket->receive_buffer_limit) continue;
        network_packet_t *copy = network_packet_allocate(0, information->header_length + length);
        if (!copy) continue;
        memory_copy(copy->data, information->header, information->header_length);
        memory_copy(copy->data + information->header_length, payload, length);
        ((ipv4_header_t *)copy->data)->total_length = htons((uint16_t)copy->length);
        copy->source_address = information->source;
        copy->destination_address = information->destination;
        copy->interface_index = information->interface->index;
        network_packet_queue_append(&socket->receive_queue, copy);
        network_socket_wakeup(socket->wait_queue);
        delivered++;
    }
    return delivered;
}
