/* kernel/net/udp/udp.c — UDP over IPv4 and IPv6: port hash table, demultiplexing, checksums, receive queues (see docs/kernel/network-stack.md, "UDP"). */
#include "udp.h"
#include "compatibility/linux/linux_uapi.h"
#include "mm/heap/heap.h"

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

udp_socket_t *udp_socket_create(int ipv6) {
    udp_socket_t *socket = kmalloc(sizeof(udp_socket_t));
    if (!socket) return NULL;
    memory_set(socket, 0, sizeof(udp_socket_t));
    socket->ipv6 = ipv6;
    if (!ipv6) socket->local_address = socket->remote_address = ip6_from_ip4(IP4_ANY);
    socket->receive_buffer_limit = UDP_DEFAULT_RECEIVE_BUFFER;
    return socket;
}

static int versions_of(const udp_socket_t *socket, const ip6_t *local) {
    return ip_socket_versions(local, socket->ipv6, socket->v6only);
}

void udp_socket_destroy(udp_socket_t *socket) {
    hash_remove(socket);
    network_packet_queue_free_all(&socket->receive_queue);
    kfree(socket);
}

/* Linux rules: two sockets may share a port when their addresses differ, or when both set SO_REUSEADDR or SO_REUSEPORT. */
static int port_conflicts(const udp_socket_t *socket, const ip6_t *address, uint16_t port) {
    for (udp_socket_t *other = *bucket_of(port); other; other = other->next) {
        if (other == socket || other->local_port != port) continue;
        if (!ip_bind_overlaps(&other->local_address, versions_of(other, &other->local_address), address, versions_of(socket, address))) continue;
        if (other->bound_interface_index && socket->bound_interface_index &&
            other->bound_interface_index != socket->bound_interface_index) continue;
        if ((other->options & socket->options & UDP_OPTION_REUSE_ADDRESS)) continue;
        if ((other->options & socket->options & UDP_OPTION_REUSE_PORT)) continue;
        return 1;
    }
    return 0;
}

int udp_socket_bind(udp_socket_t *socket, const ip6_t *address, uint16_t port) {
    if (socket->local_port) return -EINVAL;
    if (!ip6_is_any(address) && !ip_address_is_broadcast(address) && !ip_address_is_local(address)) return -EADDRNOTAVAIL;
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
    socket->local_address = *address;
    socket->local_port = port;
    hash_insert(socket);
    return 0;
}

/* The wildcard of the socket's own kind: :: for IPv6 sockets, the mapped 0.0.0.0 for IPv4 ones. */
static ip6_t wildcard_of(const udp_socket_t *socket) { return socket->ipv6 ? ip6_unspecified() : ip6_from_ip4(IP4_ANY); }

/* An IPv6 socket reaches mapped IPv4 peers only when dual-stack and not bound to an IPv6 address (Linux udpv6_sendmsg). */
static int reaches(const udp_socket_t *socket, const ip6_t *destination) {
    return (versions_of(socket, &socket->local_address) & ip_version_of(destination)) != 0;
}

int udp_socket_connect(udp_socket_t *socket, const ip6_t *address, uint16_t port) {
    socket->pending_error = 0;
    if (!port) {
        socket->remote_address = wildcard_of(socket);
        socket->remote_port = 0;
        return 0;
    }
    if (!reaches(socket, address)) return -ENETUNREACH;
    if (!socket->local_port) {
        ip6_t wildcard = wildcard_of(socket);
        int result = udp_socket_bind(socket, &wildcard, 0);
        if (result < 0) return result;
    }
    if (ip6_is_any(&socket->local_address) && !ip_address_is_broadcast(address)) {
        // Linux fixes the source address at connect time.
        ip6_t source;
        int result = ip_route_source(address, network_interface_find(socket->bound_interface_index), &source, NULL);
        if (result < 0) return result;
        socket->local_address = source;
    }
    socket->remote_address = *address;
    socket->remote_port = port;
    return 0;
}

/* Writes the UDP header; RFC 768 and RFC 8200 8.1: a computed zero checksum is sent as all ones. */
static void push_header(network_packet_t *packet, const ip_flow_t *flow, uint16_t source_port, uint16_t destination_port) {
    udp_header_t *header = (udp_header_t *)network_packet_push(packet, UDP_HEADER_LENGTH);
    header->source_port = htons(source_port);
    header->destination_port = htons(destination_port);
    header->length = htons((uint16_t)packet->length);
    header->checksum = 0;
    uint16_t checksum = transport_checksum(flow, packet->data, packet->length);
    header->checksum = checksum ? checksum : 0xFFFF;
}

static int dropped(network_packet_t *packet, int error) {
    network_packet_free(packet);
    return error;
}

/* Consumes the packet in every case. */
static int send_checked(udp_socket_t *socket, network_packet_t *packet, const ip6_t *destination, ip_send_options_t *options) {
    if (packet->length > UDP_MAXIMUM_PAYLOAD) return dropped(packet, -EMSGSIZE);
    if (!reaches(socket, destination)) return dropped(packet, -ENETUNREACH);
    if (!socket->local_port) {
        ip6_t wildcard = wildcard_of(socket);
        int result = udp_socket_bind(socket, &wildcard, 0);
        if (result < 0) return dropped(packet, result);
    }
    if (!options->interface && socket->bound_interface_index) options->interface = network_interface_find(socket->bound_interface_index);
    ip6_t source = ip_address_is_broadcast(&socket->local_address) ? wildcard_of(socket) : socket->local_address;
    if (ip6_is_any(&source)) {
        int result = ip_route_source(destination, options->interface, &source, NULL);
        if (result < 0) return dropped(packet, result);
    }
    if (ip6_is_v4_mapped(destination) && ipv4_address_is_broadcast(ip6_to_ip4(destination)) && !(socket->options & UDP_OPTION_BROADCAST))
        return dropped(packet, -EACCES);
    ip_flow_t flow = { source, *destination, IP_PROTOCOL_UDP };
    push_header(packet, &flow, socket->local_port, packet->destination_port);
    return ip_send(packet, &flow, options);
}

int udp_socket_send(udp_socket_t *socket, network_packet_t *packet, const ip_send_options_t *options) {
    ip6_t destination = packet->destination_address;
    if (!packet->destination_port) {
        if (!socket->remote_port) { network_packet_free(packet); return -EDESTADDRREQ; }
        destination = socket->remote_address;
        packet->destination_port = socket->remote_port;
    }
    ip_send_options_t send_options = options ? *options : (ip_send_options_t){ 0 };
    return send_checked(socket, packet, &destination, &send_options);
}

network_packet_t *udp_socket_take(udp_socket_t *socket) {
    network_packet_t *packet = network_packet_queue_take(&socket->receive_queue);
    if (packet) socket->receive_buffer_used -= packet->length + UDP_DATAGRAM_OVERHEAD;
    return packet;
}

static int match_score(const udp_socket_t *socket, const ip_receive_information_t *information, uint16_t source_port) {
    int score = 1;
    if (!(versions_of(socket, &socket->local_address) & ip_version_of(&information->destination))) return 0;
    if (!ip6_is_any(&socket->local_address)) {
        if (!ip6_equal(&socket->local_address, &information->destination)) return 0;
        score += 4;
    }
    if (socket->remote_port) {
        if (!ip6_equal(&socket->remote_address, &information->source) || socket->remote_port != source_port) return 0;
        score += 8;
    }
    if (socket->ipv6 == (information->ipv6 != NULL)) score += 2;   // Linux prefers the socket of the datagram's own family
    if (socket->bound_interface_index) {
        if (socket->bound_interface_index != information->interface->index) return 0;
        score += 4;
    }
    return score;
}

/* Queues one datagram (header and payload, length bytes) on the socket. */
static void enqueue(udp_socket_t *socket, const ip_receive_information_t *information, const uint8_t *segment, uint32_t length) {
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

/* RFC 768 lets IPv4 senders omit the checksum; RFC 8200 8.1 makes it mandatory for IPv6. */
static int checksum_valid(const ip_receive_information_t *information, const udp_header_t *header, uint32_t udp_length) {
    if (!header->checksum) return information->ipv4 != NULL;
    if (information->interface->hardware_type == ARPHRD_LOOPBACK) return 1;
    ip_flow_t flow = { information->source, information->destination, IP_PROTOCOL_UDP };
    return transport_checksum(&flow, header, udp_length) == 0;
}

void udp_receive(const ip_receive_information_t *information, const uint8_t *segment, uint32_t length) {
    if (length < UDP_HEADER_LENGTH) { ip_count_bad_transport(information); return; }
    const udp_header_t *header = (const udp_header_t *)segment;
    uint32_t udp_length = ntohs(header->length);
    if (udp_length < UDP_HEADER_LENGTH || udp_length > length || !checksum_valid(information, header, udp_length)) {
        ip_count_bad_transport(information);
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
    else if (!delivered) ip_send_port_unreachable(information);
}

void udp_icmp_error(const icmp_transport_error_t *error) {
    for (udp_socket_t *socket = *bucket_of(error->source_port); socket; socket = socket->next) {
        if (socket->local_port != error->source_port) continue;
        if (socket->remote_port && (!ip6_equal(&socket->remote_address, &error->destination) || socket->remote_port != error->destination_port))
            continue;
        if (!ip6_is_any(&socket->local_address) && !ip6_equal(&socket->local_address, &error->source)) continue;
        if (!socket->remote_port && !(socket->options & UDP_OPTION_RECEIVE_ERRORS)) continue;
        socket->pending_error = error->error;
        network_socket_wakeup(socket->wait_queue);
    }
}
