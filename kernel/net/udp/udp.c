/* kernel/net/udp/udp.c — UDP: port hash table, demultiplexing, checksums, receive queues (see docs/drivers/network.md, "UDP"). */
#include "udp.h"
#include "linux/linux_uapi.h"
#include "../../kernel/mm/heap.h"

#define UDP_BUCKETS               64
#define EPHEMERAL_PORT_FIRST      32768
#define EPHEMERAL_PORT_LAST       60999

typedef struct __attribute__((packed)) {
    uint16_t source_port;
    uint16_t destination_port;
    uint16_t length;
    uint16_t checksum;
} udp_header_t;

static udp_socket_t *buckets[UDP_BUCKETS];

static udp_socket_t **bucket_of(uint16_t port) { return &buckets[port % UDP_BUCKETS]; }

static void hash_insert(udp_socket_t *socket) {
    udp_socket_t **bucket = bucket_of(socket->local_port);
    socket->next = *bucket;
    *bucket = socket;
}

static void hash_remove(udp_socket_t *socket) {
    if (!socket->local_port) return;
    udp_socket_t **link = bucket_of(socket->local_port);
    while (*link && *link != socket) link = &(*link)->next;
    if (*link) *link = socket->next;
}

udp_socket_t *udp_socket_create(void) {
    udp_socket_t *socket = kmalloc(sizeof(udp_socket_t));
    if (!socket) return NULL;
    memory_set(socket, 0, sizeof(udp_socket_t));
    socket->receive_buffer_limit = UDP_DEFAULT_RECEIVE_BUFFER;
    return socket;
}

void udp_socket_destroy(udp_socket_t *socket) {
    hash_remove(socket);
    network_packet_queue_free_all(&socket->receive_queue);
    kfree(socket);
}

/* Linux rules: two sockets may share a port when their addresses differ, or when both set SO_REUSEADDR or SO_REUSEPORT. */
static int port_conflicts(const udp_socket_t *socket, ip4_t address, uint16_t port) {
    for (udp_socket_t *other = *bucket_of(port); other; other = other->next) {
        if (other == socket || other->local_port != port) continue;
        if (other->local_address && address && other->local_address != address) continue;
        if (other->bound_interface_index && socket->bound_interface_index &&
            other->bound_interface_index != socket->bound_interface_index) continue;
        if ((other->options & socket->options & UDP_OPTION_REUSE_ADDRESS)) continue;
        if ((other->options & socket->options & UDP_OPTION_REUSE_PORT)) continue;
        return 1;
    }
    return 0;
}

int udp_socket_bind(udp_socket_t *socket, ip4_t address, uint16_t port) {
    if (socket->local_port) return -EINVAL;
    if (address && address != IP4_BROADCAST && !ipv4_address_is_local(address)) return -EADDRNOTAVAIL;
    if (!port) {
        uint32_t range = EPHEMERAL_PORT_LAST - EPHEMERAL_PORT_FIRST + 1;
        uint32_t start = network_random() % range;
        for (uint32_t attempt = 0; attempt < range && !port; attempt++) {
            uint16_t candidate = (uint16_t)(EPHEMERAL_PORT_FIRST + (start + attempt) % range);
            if (!port_conflicts(socket, address, candidate)) port = candidate;
        }
        if (!port) return -EADDRINUSE;
    } else if (port_conflicts(socket, address, port)) {
        return -EADDRINUSE;
    }
    socket->local_address = address;
    socket->local_port = port;
    hash_insert(socket);
    return 0;
}

int udp_socket_connect(udp_socket_t *socket, ip4_t address, uint16_t port) {
    socket->remote_address = address;
    socket->remote_port = port;
    socket->pending_error = 0;
    if (!port) return 0;
    if (!socket->local_port) {
        int result = udp_socket_bind(socket, IP4_ANY, 0);
        if (result < 0) return result;
    }
    if (!socket->local_address && address != IP4_BROADCAST) {
        // Linux fixes the source address at connect time.
        ip4_t source;
        int result = ipv4_route_source(address, network_interface_find(socket->bound_interface_index), &source, NULL);
        if (result < 0) return result;
        socket->local_address = source;
    }
    return 0;
}

int udp_socket_send(udp_socket_t *socket, network_packet_t *packet, const ipv4_send_options_t *options) {
    ip4_t destination = packet->destination_address;
    uint16_t port = packet->destination_port;
    if (!port) {
        if (!socket->remote_port) { network_packet_free(packet); return -EDESTADDRREQ; }
        destination = socket->remote_address;
        port = socket->remote_port;
    }
    if (packet->length > UDP_MAXIMUM_PAYLOAD) { network_packet_free(packet); return -EMSGSIZE; }
    if (!socket->local_port) {
        int result = udp_socket_bind(socket, IP4_ANY, 0);
        if (result < 0) { network_packet_free(packet); return result; }
    }
    ipv4_send_options_t send_options = options ? *options : (ipv4_send_options_t){ 0 };
    if (!send_options.interface && socket->bound_interface_index)
        send_options.interface = network_interface_find(socket->bound_interface_index);
    ip4_t source = socket->local_address == IP4_BROADCAST ? IP4_ANY : socket->local_address;
    if (!source) {
        int result = ipv4_route_source(destination, send_options.interface, &source, NULL);
        if (result < 0) { network_packet_free(packet); return result; }
    }
    if (ipv4_address_is_broadcast(destination) && !(socket->options & UDP_OPTION_BROADCAST)) {
        network_packet_free(packet);
        return -EACCES;
    }
    udp_header_t *header = (udp_header_t *)network_packet_push(packet, UDP_HEADER_LENGTH);
    header->source_port = htons(socket->local_port);
    header->destination_port = htons(port);
    header->length = htons((uint16_t)packet->length);
    header->checksum = 0;
    uint16_t checksum = transport_checksum(&(ipv4_flow_t){ source, destination, IP_PROTOCOL_UDP }, packet->data, packet->length);
    header->checksum = checksum ? checksum : 0xFFFF;   // RFC 768: a computed zero is sent as all ones
    return ipv4_send(packet, &(ipv4_flow_t){ source, destination, IP_PROTOCOL_UDP }, &send_options);
}

network_packet_t *udp_socket_take(udp_socket_t *socket) {
    network_packet_t *packet = network_packet_queue_take(&socket->receive_queue);
    if (packet) socket->receive_buffer_used -= packet->length + UDP_DATAGRAM_OVERHEAD;
    return packet;
}

static int match_score(const udp_socket_t *socket, const ipv4_receive_information_t *information, uint16_t source_port) {
    int score = 1;
    if (socket->local_address) {
        if (socket->local_address != information->destination) return 0;
        score += 4;
    }
    if (socket->remote_port) {
        if (socket->remote_address != information->source || socket->remote_port != source_port) return 0;
        score += 8;
    }
    if (socket->bound_interface_index) {
        if (socket->bound_interface_index != information->interface->index) return 0;
        score += 4;
    }
    return score;
}

/* Queues one datagram (header and payload, length bytes) on the socket. */
static void enqueue(udp_socket_t *socket, const ipv4_receive_information_t *information, const uint8_t *segment, uint32_t length) {
    const udp_header_t *header = (const udp_header_t *)segment;
    uint16_t source_port = ntohs(header->source_port), destination_port = ntohs(header->destination_port);
    const uint8_t *payload = segment + UDP_HEADER_LENGTH;
    length -= UDP_HEADER_LENGTH;
    if (!socket->kernel_receive && socket->receive_buffer_used + length + UDP_DATAGRAM_OVERHEAD > socket->receive_buffer_limit) {
        socket->drops++;   // a full receive buffer drops the datagram, as Linux does
        return;
    }
    network_packet_t *packet = network_packet_allocate(0, length);
    if (!packet) { socket->drops++; return; }
    memory_copy(packet->data, payload, length);
    packet->source_address = information->source;
    packet->destination_address = information->destination;
    packet->source_port = source_port;
    packet->destination_port = destination_port;
    packet->interface_index = information->interface->index;
    if (socket->kernel_receive) {
        socket->kernel_receive(socket, packet);
        network_packet_free(packet);
        return;
    }
    socket->receive_buffer_used += length + UDP_DATAGRAM_OVERHEAD;
    network_packet_queue_append(&socket->receive_queue, packet);
    network_socket_wakeup(socket->wait_queue);
}

void udp_receive(const ipv4_receive_information_t *information, const uint8_t *segment, uint32_t length) {
    if (length < UDP_HEADER_LENGTH) { ipv4_drops.bad_transport++; return; }
    const udp_header_t *header = (const udp_header_t *)segment;
    uint32_t udp_length = ntohs(header->length);
    if (udp_length < UDP_HEADER_LENGTH || udp_length > length) { ipv4_drops.bad_transport++; return; }
    if (header->checksum && information->interface->hardware_type != ARPHRD_LOOPBACK &&
        transport_checksum(&(ipv4_flow_t){ information->source, information->destination, IP_PROTOCOL_UDP }, segment, udp_length) != 0) {
        ipv4_drops.bad_transport++;
        return;
    }
    uint16_t source_port = ntohs(header->source_port), destination_port = ntohs(header->destination_port);
    udp_socket_t *best = NULL;
    int best_score = 0, delivered = 0;
    for (udp_socket_t *socket = *bucket_of(destination_port); socket; socket = socket->next) {
        if (socket->local_port != destination_port) continue;
        int score = match_score(socket, information, source_port);
        if (!score) continue;
        if (information->broadcast) {
            enqueue(socket, information, segment, udp_length);
            delivered++;
        } else if (score > best_score) {
            best = socket;
            best_score = score;
        }
    }
    if (best) enqueue(best, information, segment, udp_length);
    else if (!delivered && !information->broadcast) icmp_send_error(information, ICMP_DESTINATION_UNREACHABLE, ICMP_PORT_UNREACHABLE, 0);
}

void udp_icmp_error(const icmp_transport_error_t *error) {
    for (udp_socket_t *socket = *bucket_of(error->source_port); socket; socket = socket->next) {
        if (socket->local_port != error->source_port) continue;
        if (socket->remote_port && (socket->remote_address != error->destination || socket->remote_port != error->destination_port)) continue;
        if (!socket->remote_port && !(socket->options & UDP_OPTION_RECEIVE_ERRORS)) continue;
        socket->pending_error = error->error;
        network_socket_wakeup(socket->wait_queue);
    }
}
