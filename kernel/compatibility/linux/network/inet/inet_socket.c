/* kernel/compatibility/linux/network/inet/inet_socket.c — AF_INET and AF_INET6: socket creation, shared options, UDP and raw datagram sockets (see docs/kernel/linux-abi.md, "Sockets"). */
#include "inet_socket.h"
#include "net/core/network_interface.h"
#include "net/ip/raw.h"
#include "net/udp/udp.h"
#include "net/core/network_lock.h"
#include "mm/heap/heap.h"

typedef struct {
    socket_common_t common;
    inet_options_t  options;
    udp_socket_t   *udp;
    raw_socket_t   *raw;
    int             read_shutdown;
} datagram_socket_t;

struct in_pktinfo { int32_t ipi_ifindex; uint32_t ipi_spec_dst; uint32_t ipi_addr; };
struct in6_pktinfo { uint8_t ipi6_addr[16]; int32_t ipi6_ifindex; };

/* ── Shared AF_INET helpers ──────────────────────────────────────────── */

void inet_options_initialize(inet_options_t *options, int ipv6, uint32_t receive_buffer, uint32_t send_buffer) {
    memory_set(options, 0, sizeof(inet_options_t));
    options->ipv6 = (uint8_t)ipv6;
    options->path_mtu_discovery = 1;
    options->receive_buffer = receive_buffer;
    options->send_buffer = send_buffer;
}

static uint32_t clamp_buffer(int requested, int forced) {
    uint32_t value = requested < 0 ? 0 : (uint32_t)requested;
    if (!forced && value > SOCKET_MAXIMUM_BUFFER) value = SOCKET_MAXIMUM_BUFFER;
    value *= 2;   // Linux doubles the value to leave room for bookkeeping, and getsockopt reports the doubled value
    return value < SOCKET_MINIMUM_BUFFER ? SOCKET_MINIMUM_BUFFER : value;
}

static uint32_t flag_for_option(int option) {
    switch (option) {
    case SO_REUSEADDR: return INET_OPTION_REUSE_ADDRESS;
    case SO_REUSEPORT: return INET_OPTION_REUSE_PORT;
    case SO_BROADCAST: return INET_OPTION_BROADCAST;
    case SO_KEEPALIVE: return INET_OPTION_KEEPALIVE;
    default:           return 0;
    }
}

/* A hop limit or traffic class value: -1 means the default (stored as 0). */
static int64_t byte_or_default(int integer, uint8_t *stored) {
    if (integer < -1 || integer > 255) return -EINVAL;
    *stored = (uint8_t)(integer == -1 ? 0 : integer);
    return 0;
}

static int64_t ipv6_option_set(inet_options_t *options, int name, int integer) {
    switch (name) {
    case IPV6_V6ONLY:
        if (options->bound) return -EINVAL;
        options->v6only = integer != 0;
        return 0;
    case IPV6_UNICAST_HOPS: return byte_or_default(integer, &options->hop_limit);
    case IPV6_TCLASS:       return byte_or_default(integer, &options->traffic_class);
    case IPV6_RECVPKTINFO:  options->ipv6_packet_information = integer != 0; return 0;
    case IPV6_RECVERR:      options->receive_errors = integer != 0; return 0;
    case IPV6_MTU_DISCOVER:
        if (integer < 0 || integer > 5) return -EINVAL;
        options->path_mtu_discovery = (uint8_t)integer;
        return 0;
    default:                return -ENOPROTOOPT;
    }
}

static int64_t ipv6_option_get(const inet_options_t *options, socket_option_t *option) {
    switch (option->name) {
    case IPV6_V6ONLY:       return socket_option_put_integer(option, options->v6only);
    case IPV6_UNICAST_HOPS: return socket_option_put_integer(option, options->hop_limit ? options->hop_limit : IPV6_DEFAULT_HOP_LIMIT);
    case IPV6_TCLASS:       return socket_option_put_integer(option, options->traffic_class);
    case IPV6_RECVPKTINFO:  return socket_option_put_integer(option, options->ipv6_packet_information);
    case IPV6_RECVERR:      return socket_option_put_integer(option, options->receive_errors);
    case IPV6_MTU_DISCOVER: return socket_option_put_integer(option, options->path_mtu_discovery);
    default:                return -ENOPROTOOPT;
    }
}

int64_t inet_options_set(inet_options_t *options, const socket_option_t *option) {
    if (option->level == SOL_SOCKET && option->name == SO_BINDTODEVICE) {
        char name[NETWORK_INTERFACE_NAME_LENGTH] = { 0 };
        uint32_t copied = option->length < sizeof(name) - 1 ? option->length : sizeof(name) - 1;
        memory_copy(name, option->value, copied);
        if (!name[0]) { options->bound_interface_index = 0; return 0; }
        network_interface_t *interface = network_interface_find_by_name(name);
        if (!interface) return -ENODEV;
        options->bound_interface_index = interface->index;
        return 0;
    }
    int integer;
    int64_t result = socket_option_integer(option, &integer);
    if (option->level == SOL_SOCKET) {
        uint32_t flag = flag_for_option(option->name);
        if (flag) {
            if (result < 0) return result;
            if (integer) options->socket_options |= flag; else options->socket_options &= ~flag;
            return 0;
        }
        if (option->name == SO_RCVBUF || option->name == SO_RCVBUFFORCE) {
            if (result < 0) return result;
            options->receive_buffer = clamp_buffer(integer, option->name == SO_RCVBUFFORCE);
            return 0;
        }
        if (option->name == SO_SNDBUF || option->name == SO_SNDBUFFORCE) {
            if (result < 0) return result;
            options->send_buffer = clamp_buffer(integer, option->name == SO_SNDBUFFORCE);
            return 0;
        }
        return -ENOPROTOOPT;
    }
    if (option->level == SOL_IPV6) return options->ipv6 ? (result < 0 ? result : ipv6_option_set(options, option->name, integer)) : -ENOPROTOOPT;
    if (option->level != SOL_IP) return -ENOPROTOOPT;
    if (result < 0) return result;
    switch (option->name) {
    case IP_TTL:
        if (integer == -1) integer = 0;
        if (integer < 0 || integer > 255) return -EINVAL;
        options->time_to_live = (uint8_t)integer;
        return 0;
    case IP_TOS:         options->type_of_service = (uint8_t)integer; return 0;
    case IP_PKTINFO:     options->packet_information = integer != 0; return 0;
    case IP_RECVERR:     options->receive_errors = integer != 0; return 0;
    case IP_MTU_DISCOVER:
        if (integer < 0 || integer > 5) return -EINVAL;
        options->path_mtu_discovery = (uint8_t)integer;
        return 0;
    default:             return -ENOPROTOOPT;
    }
}

int64_t inet_options_get(const inet_options_t *options, socket_option_t *option) {
    if (option->level == SOL_SOCKET) {
        uint32_t flag = flag_for_option(option->name);
        if (flag) return socket_option_put_integer(option, (options->socket_options & flag) != 0);
        if (option->name == SO_RCVBUF) return socket_option_put_integer(option, (int)options->receive_buffer);
        if (option->name == SO_SNDBUF) return socket_option_put_integer(option, (int)options->send_buffer);
        if (option->name == SO_BINDTODEVICE) {
            network_interface_t *interface = network_interface_find(options->bound_interface_index);
            const char *name = interface ? interface->name : "";
            uint32_t name_length = 0;
            while (name[name_length]) name_length++;
            if (option->length < name_length + 1) return -EINVAL;
            memory_copy(option->value, name, name_length + 1);
            option->length = name_length + 1;
            return 0;
        }
        return -ENOPROTOOPT;
    }
    if (option->level == SOL_IPV6) return options->ipv6 ? ipv6_option_get(options, option) : -ENOPROTOOPT;
    if (option->level != SOL_IP) return -ENOPROTOOPT;
    switch (option->name) {
    case IP_TTL:          return socket_option_put_integer(option, options->time_to_live ? options->time_to_live : IPV4_DEFAULT_TTL);
    case IP_TOS:          return socket_option_put_integer(option, options->type_of_service);
    case IP_PKTINFO:      return socket_option_put_integer(option, options->packet_information);
    case IP_RECVERR:      return socket_option_put_integer(option, options->receive_errors);
    case IP_MTU_DISCOVER: return socket_option_put_integer(option, options->path_mtu_discovery);
    default:              return -ENOPROTOOPT;
    }
}

int64_t inet_address_parse(const socket_address_t *address, const inet_options_t *options, inet_endpoint_t *endpoint) {
    memory_set(endpoint, 0, sizeof(inet_endpoint_t));
    if (address->length >= sizeof(uint16_t)) {
        if (address->family == AF_UNSPEC) {
            endpoint->unspecified = 1;
            if (!options->ipv6) endpoint->address = ip6_from_ip4(IP4_ANY);
            return 0;
        }
        if (address->family != (options->ipv6 ? AF_INET6 : AF_INET)) return -EAFNOSUPPORT;
    }
    if (!options->ipv6) {
        if (address->length < sizeof(struct sockaddr_in)) return -EINVAL;
        endpoint->address = ip6_from_ip4(address->inet.sin_addr);
        endpoint->port = ntohs(address->inet.sin_port);
        return 0;
    }
    if (address->length < SIN6_LEN_RFC2133) return -EINVAL;
    memory_copy(endpoint->address.bytes, address->inet6.sin6_addr, sizeof(ip6_t));
    endpoint->port = ntohs(address->inet6.sin6_port);
    if (address->length >= sizeof(struct sockaddr_in6) && ip6_is_link_local(&endpoint->address)) endpoint->scope_id = address->inet6.sin6_scope_id;
    return 0;
}

void inet_address_write(socket_address_t *address, const inet_options_t *options, const inet_endpoint_t *endpoint) {
    if (!options->ipv6) {
        address->inet = (struct sockaddr_in){ .sin_family = AF_INET, .sin_port = htons(endpoint->port), .sin_addr = ip6_to_ip4(&endpoint->address) };
        address->length = sizeof(struct sockaddr_in);
        return;
    }
    address->inet6 = (struct sockaddr_in6){ .sin6_family = AF_INET6, .sin6_port = htons(endpoint->port),
                                            .sin6_scope_id = ip6_is_link_local(&endpoint->address) ? endpoint->scope_id : 0 };
    memory_copy(address->inet6.sin6_addr, endpoint->address.bytes, sizeof(ip6_t));
    address->length = sizeof(struct sockaddr_in6);
}

void inet_send_options(const inet_options_t *options, const ip6_t *destination, ip_send_options_t *send) {
    int ipv4 = ip6_is_v4_mapped(destination);
    send->hop_limit = ipv4 ? options->time_to_live : options->hop_limit;
    send->traffic_class = ipv4 || !options->ipv6 ? options->type_of_service : options->traffic_class;
    send->interface = network_interface_find(options->bound_interface_index);
}

/* ── Datagram sockets: UDP and raw ───────────────────────────────────── */

static void apply_udp_options(datagram_socket_t *socket) {
    udp_socket_t *udp = socket->udp;
    uint32_t flags = socket->options.socket_options;
    udp->options = ((flags & INET_OPTION_BROADCAST) ? UDP_OPTION_BROADCAST : 0) |
                   ((flags & INET_OPTION_REUSE_ADDRESS) ? UDP_OPTION_REUSE_ADDRESS : 0) |
                   ((flags & INET_OPTION_REUSE_PORT) ? UDP_OPTION_REUSE_PORT : 0) |
                   (socket->options.receive_errors ? UDP_OPTION_RECEIVE_ERRORS : 0);
    udp->v6only = socket->options.v6only;
    udp->bound_interface_index = socket->options.bound_interface_index;
    udp->receive_buffer_limit = socket->options.receive_buffer;
}

static network_packet_queue_t *receive_queue_of(datagram_socket_t *socket) {
    return socket->udp ? &socket->udp->receive_queue : &socket->raw->receive_queue;
}

static int datagram_pending_error(datagram_socket_t *socket) { return socket->udp ? socket->udp->pending_error : 0; }

static int datagram_readable(open_file_t *file) {
    datagram_socket_t *socket = file->private_data;
    return receive_queue_of(socket)->head || datagram_pending_error(socket) || socket->read_shutdown;
}

static int datagram_poll(open_file_t *file, poll_table_t *table) {
    datagram_socket_t *socket = file->private_data;
    poll_wait(table, &socket->common.queue);
    int ready = POLLOUT;
    network_lock_acquire();
    if (receive_queue_of(socket)->head || socket->read_shutdown) ready |= POLLIN;
    if (datagram_pending_error(socket)) ready |= POLLERR;
    network_lock_release();
    return ready;
}

static int64_t datagram_bind(open_file_t *file, const socket_address_t *address) {
    datagram_socket_t *socket = file->private_data;
    inet_endpoint_t endpoint;
    int64_t result = inet_address_parse(address, &socket->options, &endpoint);
    if (result < 0) return result;
    if (endpoint.unspecified) return -EAFNOSUPPORT;
    if (socket->raw) {
        if (!ip6_is_any(&endpoint.address) && !ip_address_is_local(&endpoint.address)) return -EADDRNOTAVAIL;
        socket->raw->local_address = endpoint.address;
        return 0;
    }
    apply_udp_options(socket);
    result = udp_socket_bind(socket->udp, &endpoint.address, endpoint.port);
    if (result == 0) socket->options.bound = 1;
    return result;
}

static int64_t datagram_connect(open_file_t *file, const socket_address_t *address) {
    datagram_socket_t *socket = file->private_data;
    inet_endpoint_t endpoint;
    int64_t result = inet_address_parse(address, &socket->options, &endpoint);
    if (result < 0) return result;
    if (socket->raw) { socket->raw->remote_address = endpoint.address; return 0; }
    apply_udp_options(socket);
    if (!endpoint.unspecified && !endpoint.port) return -EINVAL;
    result = udp_socket_connect(socket->udp, &endpoint.address, endpoint.unspecified ? 0 : endpoint.port);
    if (socket->udp->local_port) socket->options.bound = 1;
    return result;
}

static int take_pending_error(datagram_socket_t *socket) {
    int error = datagram_pending_error(socket);
    if (socket->udp) socket->udp->pending_error = 0;
    return error;
}

static int64_t datagram_send(open_file_t *file, socket_message_t *message, int flags) {
    (void)flags;
    datagram_socket_t *socket = file->private_data;
    inet_endpoint_t endpoint = { 0 };
    int addressed = message->address.length != 0;
    if (addressed) {
        int64_t result = inet_address_parse(&message->address, &socket->options, &endpoint);
        if (result < 0) return result;
        addressed = !endpoint.unspecified;
        if (socket->udp && addressed && !endpoint.port) return -EINVAL;
    }
    int error = take_pending_error(socket);
    if (error) return -error;
    uint64_t length = socket_message_length(message);
    if (length > UDP_MAXIMUM_PAYLOAD + (socket->raw ? UDP_HEADER_LENGTH : 0)) return -EMSGSIZE;
    const ip6_t *destination = addressed ? &endpoint.address : socket->udp ? &socket->udp->remote_address : &socket->raw->remote_address;
    ip_send_options_t options = { .dont_fragment = socket->raw ? 0 : socket->options.path_mtu_discovery >= 2 };
    inet_send_options(&socket->options, destination, &options);
    if (!options.interface && endpoint.scope_id && !(options.interface = network_interface_find((int)endpoint.scope_id))) return -ENODEV;
    network_packet_t *packet = network_packet_allocate(NETWORK_PACKET_HEADROOM, (uint32_t)length);
    if (!packet) return -ENOBUFS;
    if (socket_message_gather(message, 0, packet->data, length) < length) { network_packet_free(packet); return -EFAULT; }
    int result;
    if (socket->raw) {
        result = raw_socket_send(socket->raw, packet, addressed ? &endpoint.address : NULL, &options);
    } else {
        apply_udp_options(socket);
        packet->destination_address = endpoint.address;
        packet->destination_port = addressed ? endpoint.port : 0;
        result = udp_socket_send(socket->udp, packet, &options);
        if (socket->udp->local_port) socket->options.bound = 1;
    }
    return result < 0 ? result : (int64_t)length;
}

/* IP_PKTINFO for IPv4 sockets, IPV6_PKTINFO (with mapped addresses for IPv4 datagrams) for IPv6 ones. */
static void put_packet_information(datagram_socket_t *socket, socket_message_t *message, const network_packet_t *packet) {
    if (socket->options.ipv6 && socket->options.ipv6_packet_information) {
        struct { struct cmsghdr header; struct in6_pktinfo information; } control = {
            .header = { .cmsg_len = sizeof(struct cmsghdr) + sizeof(struct in6_pktinfo), .cmsg_level = SOL_IPV6, .cmsg_type = IPV6_PKTINFO },
            .information = { .ipi6_ifindex = packet->interface_index },
        };
        memory_copy(control.information.ipi6_addr, packet->destination_address.bytes, sizeof(ip6_t));
        socket_message_put_control(message, &control.header);
        return;
    }
    if (!socket->options.packet_information || !ip6_is_v4_mapped(&packet->destination_address)) return;
    network_interface_t *interface = network_interface_find(packet->interface_index);
    ip4_t destination = ip6_to_ip4(&packet->destination_address);
    struct { struct cmsghdr header; struct in_pktinfo information; } control = {
        .header = { .cmsg_len = sizeof(struct cmsghdr) + sizeof(struct in_pktinfo), .cmsg_level = SOL_IP, .cmsg_type = IP_PKTINFO },
        .information = {
            .ipi_ifindex = packet->interface_index,
            .ipi_spec_dst = interface && interface->has_address ? interface->ipv4.address : destination,
            .ipi_addr = destination,
        },
    };
    socket_message_put_control(message, &control.header);
}

static int64_t datagram_receive(open_file_t *file, socket_message_t *message, int flags) {
    datagram_socket_t *socket = file->private_data;
    int64_t waited = socket_wait(file, datagram_readable, flags, 0);
    if (waited < 0) return waited;
    int error = take_pending_error(socket);
    if (error) return -error;
    network_packet_queue_t *queue = receive_queue_of(socket);
    network_packet_t *packet = queue->head;
    if (!packet) return 0;   // shut down for reading
    uint64_t capacity = socket_message_length(message);
    uint64_t wanted = packet->length < capacity ? packet->length : capacity;
    uint64_t copied = socket_message_scatter(message, 0, packet->data, wanted);
    if (copied < packet->length) message->flags |= MSG_TRUNC;
    inet_endpoint_t source = { packet->source_address, socket->raw ? 0 : packet->source_port, (uint32_t)packet->interface_index, 0 };
    inet_address_write(&message->address, &socket->options, &source);
    put_packet_information(socket, message, packet);
    int64_t result = (flags & MSG_TRUNC) ? (int64_t)packet->length : (int64_t)copied;
    if (copied < wanted) result = -EFAULT;   // Linux drops the datagram as well
    if (!(flags & MSG_PEEK)) {
        network_packet_t *taken = socket->udp ? udp_socket_take(socket->udp) : network_packet_queue_take(queue);
        network_packet_free(taken);
    }
    return result;
}

static int64_t datagram_shutdown(open_file_t *file, int how) {
    datagram_socket_t *socket = file->private_data;
    if (how != SHUT_WR) socket->read_shutdown = 1;
    linux_wait_queue_wake(&socket->common.queue, LINUX_WAKE_ALL);
    return socket->udp && !socket->udp->remote_port ? -ENOTCONN : 0;
}

static int64_t datagram_name(open_file_t *file, socket_address_t *address, int peer) {
    datagram_socket_t *socket = file->private_data;
    inet_endpoint_t endpoint = { 0 };
    if (socket->raw) {
        endpoint.address = peer ? socket->raw->remote_address : socket->raw->local_address;
        if (peer && ip6_is_any(&endpoint.address)) return -ENOTCONN;
    } else {
        if (peer && !socket->udp->remote_port) return -ENOTCONN;
        endpoint.address = peer ? socket->udp->remote_address : socket->udp->local_address;
        endpoint.port = peer ? socket->udp->remote_port : socket->udp->local_port;
        endpoint.scope_id = (uint32_t)socket->udp->bound_interface_index;
    }
    inet_address_write(address, &socket->options, &endpoint);
    return 0;
}

/* RFC 3542 3.1: ICMP6_FILTER is 256 bits, one per ICMPv6 type. */
static int64_t raw_option_set(raw_socket_t *raw, const socket_option_t *option) {
    int integer;
    if (option->level == SOL_RAW && option->name == ICMP_FILTER && !raw->ipv6) {
        if (raw->protocol != IPPROTO_ICMP) return -EOPNOTSUPP;
        if (option->length < sizeof(uint32_t)) return -EINVAL;
        memory_copy(&raw->icmp_filter, option->value, sizeof(uint32_t));
        return 0;
    }
    if (option->level == SOL_ICMPV6 && option->name == ICMP6_FILTER && raw->ipv6) {
        if (raw->protocol != IPPROTO_ICMPV6) return -EOPNOTSUPP;
        uint32_t copied = option->length < sizeof(raw->icmpv6_filter) ? option->length : sizeof(raw->icmpv6_filter);
        memory_copy(raw->icmpv6_filter, option->value, copied);
        return 0;
    }
    int64_t result = socket_option_integer(option, &integer);
    if (option->level == SOL_IP && option->name == IP_HDRINCL && !raw->ipv6) {
        if (result < 0) return result;
        raw->header_included = integer != 0;
        return 0;
    }
    if ((option->level == SOL_RAW || option->level == SOL_IPV6) && option->name == IPV6_CHECKSUM && raw->ipv6) {
        if (result < 0) return result;
        if (raw->protocol == IPPROTO_ICMPV6 || (integer > 0 && (integer & 1)) || integer < -1) return -EINVAL;   // Linux do_rawv6_setsockopt rules
        raw->checksum_offset = integer;
        return 0;
    }
    return -ENOPROTOOPT;
}

static int64_t raw_option_get(const raw_socket_t *raw, socket_option_t *option) {
    if (option->level == SOL_IP && option->name == IP_HDRINCL && !raw->ipv6) return socket_option_put_integer(option, raw->header_included);
    if ((option->level == SOL_RAW || option->level == SOL_IPV6) && option->name == IPV6_CHECKSUM && raw->ipv6)
        return socket_option_put_integer(option, raw->checksum_offset);
    const void *filter = NULL;
    uint32_t filter_length = 0;
    if (option->level == SOL_RAW && option->name == ICMP_FILTER && !raw->ipv6) { filter = &raw->icmp_filter; filter_length = sizeof(uint32_t); }
    if (option->level == SOL_ICMPV6 && option->name == ICMP6_FILTER && raw->ipv6) { filter = raw->icmpv6_filter; filter_length = sizeof(raw->icmpv6_filter); }
    if (!filter) return -ENOPROTOOPT;
    if (option->length < filter_length) return -EINVAL;
    memory_copy(option->value, filter, filter_length);
    option->length = filter_length;
    return 0;
}

static int64_t datagram_set_option(open_file_t *file, const socket_option_t *option) {
    datagram_socket_t *socket = file->private_data;
    if (socket->raw) {
        int64_t result = raw_option_set(socket->raw, option);
        if (result != -ENOPROTOOPT) return result;
    }
    int64_t result = inet_options_set(&socket->options, option);
    if (result == 0 && socket->udp) apply_udp_options(socket);
    if (result == 0 && socket->raw) socket->raw->receive_buffer_limit = socket->options.receive_buffer;
    return result;
}

static int64_t datagram_get_option(open_file_t *file, socket_option_t *option) {
    datagram_socket_t *socket = file->private_data;
    if (option->level == SOL_SOCKET && option->name == SO_ERROR) return socket_option_put_integer(option, take_pending_error(socket));
    if (socket->raw) {
        int64_t result = raw_option_get(socket->raw, option);
        if (result != -ENOPROTOOPT) return result;
    }
    int asks_mtu = (option->level == SOL_IP && option->name == IP_MTU) || (option->level == SOL_IPV6 && option->name == IPV6_MTU);
    if (socket->udp && asks_mtu) {
        if (!socket->udp->remote_port) return -ENOTCONN;
        ip6_t source;
        uint32_t mtu;
        if (ip_route_source(&socket->udp->remote_address, NULL, &source, &mtu) < 0) return -ENOTCONN;
        return socket_option_put_integer(option, (int)mtu);
    }
    return inet_options_get(&socket->options, option);
}

static int64_t datagram_ioctl(open_file_t *file, uint64_t request, uint64_t argument) {
    datagram_socket_t *socket = file->private_data;
    if (request == FIONREAD) {
        // Linux reports the size of the next datagram, not the whole queue.
        network_lock_acquire();
        network_packet_t *next = receive_queue_of(socket)->head;
        int32_t length = next ? (int32_t)next->length : 0;
        network_lock_release();
        return put_user(length, argument);
    }
    return network_interface_ioctl(request, argument);
}

static void datagram_release(open_file_t *file) {
    datagram_socket_t *socket = file->private_data;
    network_lock_acquire();
    if (socket->udp) udp_socket_destroy(socket->udp);
    if (socket->raw) raw_socket_destroy(socket->raw);
    network_lock_release();
    kfree(socket);
}

static const socket_family_operations_t datagram_family = {
    .bind = datagram_bind, .connect = datagram_connect, .send = datagram_send, .receive = datagram_receive,
    .shutdown = datagram_shutdown, .name = datagram_name, .set_option = datagram_set_option, .get_option = datagram_get_option,
    .network_stack = 1,
};

static const file_operations_t datagram_operations = {
    .read = socket_file_read, .write = socket_file_write, .poll = datagram_poll, .ioctl = datagram_ioctl,
    .release = datagram_release, .lock_free = 1,
};

static int datagram_socket_create(const socket_request_t *request, open_file_t **file) {
    int ipv6 = request->domain == AF_INET6;
    datagram_socket_t *socket = kmalloc(sizeof(datagram_socket_t));
    if (!socket) return -ENOMEM;
    memory_set(socket, 0, sizeof(datagram_socket_t));
    socket->common.family = &datagram_family;
    socket->common.domain = request->domain;
    socket->common.type = request->type;
    socket->common.protocol = request->protocol;
    inet_options_initialize(&socket->options, ipv6, SOCKET_MAXIMUM_BUFFER, SOCKET_MAXIMUM_BUFFER);
    if (request->type == SOCK_RAW) socket->raw = raw_socket_create((uint8_t)request->protocol, ipv6);
    else socket->udp = udp_socket_create(ipv6);
    if (!socket->raw && !socket->udp) { kfree(socket); return -ENOMEM; }
    if (socket->raw) {
        socket->raw->header_included = !ipv6 && request->protocol == IPPROTO_RAW;
        socket->raw->wait_queue = &socket->common.queue;
    } else {
        socket->udp->wait_queue = &socket->common.queue;
    }
    *file = socket_file_create(&datagram_operations, &socket->common, request->status_flags);
    if (!*file) { datagram_release(&(open_file_t){ .private_data = socket }); return -ENOMEM; }
    return 0;
}

static int socket_create_for_type(const socket_request_t *request, open_file_t **file) {
    int ipv6 = request->domain == AF_INET6;
    socket_request_t resolved = *request;
    switch (request->type) {
    case SOCK_STREAM:
        if (request->protocol && request->protocol != IPPROTO_TCP) return -EPROTONOSUPPORT;
        return tcp_socket_create(ipv6, request->status_flags, file);
    case SOCK_DGRAM:
        // ICMP "ping" sockets are refused as with Linux's default net.ipv4.ping_group_range ("1 0").
        if (request->protocol == (ipv6 ? IPPROTO_ICMPV6 : IPPROTO_ICMP)) return -EACCES;
        if (request->protocol && request->protocol != IPPROTO_UDP) return -EPROTONOSUPPORT;
        resolved.protocol = IPPROTO_UDP;
        return datagram_socket_create(&resolved, file);
    case SOCK_RAW:
        if (request->protocol <= 0 || request->protocol > 255) return -EPROTONOSUPPORT;
        return datagram_socket_create(request, file);
    default:
        return -ESOCKTNOSUPPORT;
    }
}

int inet_socket_create(const socket_request_t *request, open_file_t **file) {
    network_lock_acquire();
    int result = socket_create_for_type(request, file);
    network_lock_release();
    return result;
}
