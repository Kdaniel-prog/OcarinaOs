/* kernel/linux/inet_socket.c — AF_INET: socket creation, shared options, UDP and raw datagram sockets (see docs/linux-abi.md, "Sockets"). */
#include "inet_socket.h"
#include "core/network_interface.h"
#include "core/raw.h"
#include "udp/udp.h"
#include "../../kernel/mm/heap.h"

typedef struct {
    socket_common_t common;
    inet_options_t  options;
    udp_socket_t   *udp;
    raw_socket_t   *raw;
    int             read_shutdown;
} datagram_socket_t;

struct in_pktinfo { int32_t ipi_ifindex; uint32_t ipi_spec_dst; uint32_t ipi_addr; };

/* ── Shared AF_INET helpers ──────────────────────────────────────────── */

void inet_options_initialize(inet_options_t *options, uint32_t receive_buffer, uint32_t send_buffer) {
    memory_set(options, 0, sizeof(inet_options_t));
    options->path_mtu_discovery = 1;
    options->receive_buffer = receive_buffer;
    options->send_buffer = send_buffer;
}

int64_t inet_option_integer(const uint8_t *value, uint32_t length, int *result) {
    if (length >= sizeof(int32_t)) { memory_copy(result, value, sizeof(int32_t)); return 0; }
    if (length == 1) { *result = value[0]; return 0; }
    return -EINVAL;
}

int64_t inet_option_put_integer(uint8_t *value, uint32_t *length, int integer) {
    if (*length < sizeof(int32_t)) return -EINVAL;
    memory_copy(value, &integer, sizeof(int32_t));
    *length = sizeof(int32_t);
    return 0;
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

int64_t inet_options_set(inet_options_t *options, int level, int option, const uint8_t *value, uint32_t length) {
    if (level == SOL_SOCKET && option == SO_BINDTODEVICE) {
        char name[NETWORK_INTERFACE_NAME_LENGTH] = { 0 };
        uint32_t copied = length < sizeof(name) - 1 ? length : sizeof(name) - 1;
        memory_copy(name, value, copied);
        if (!name[0]) { options->bound_interface_index = 0; return 0; }
        network_interface_t *interface = network_interface_find_by_name(name);
        if (!interface) return -ENODEV;
        options->bound_interface_index = interface->index;
        return 0;
    }
    int integer;
    int64_t result = inet_option_integer(value, length, &integer);
    if (level == SOL_SOCKET) {
        uint32_t flag = flag_for_option(option);
        if (flag) {
            if (result < 0) return result;
            if (integer) options->socket_options |= flag; else options->socket_options &= ~flag;
            return 0;
        }
        if (option == SO_RCVBUF || option == SO_RCVBUFFORCE) {
            if (result < 0) return result;
            options->receive_buffer = clamp_buffer(integer, option == SO_RCVBUFFORCE);
            return 0;
        }
        if (option == SO_SNDBUF || option == SO_SNDBUFFORCE) {
            if (result < 0) return result;
            options->send_buffer = clamp_buffer(integer, option == SO_SNDBUFFORCE);
            return 0;
        }
        return -ENOPROTOOPT;
    }
    if (level != SOL_IP) return -ENOPROTOOPT;
    if (result < 0) return result;
    switch (option) {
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

int64_t inet_options_get(const inet_options_t *options, int level, int option, uint8_t *value, uint32_t *length) {
    if (level == SOL_SOCKET) {
        uint32_t flag = flag_for_option(option);
        if (flag) return inet_option_put_integer(value, length, (options->socket_options & flag) != 0);
        if (option == SO_RCVBUF) return inet_option_put_integer(value, length, (int)options->receive_buffer);
        if (option == SO_SNDBUF) return inet_option_put_integer(value, length, (int)options->send_buffer);
        if (option == SO_BINDTODEVICE) {
            network_interface_t *interface = network_interface_find(options->bound_interface_index);
            const char *name = interface ? interface->name : "";
            uint32_t name_length = 0;
            while (name[name_length]) name_length++;
            if (*length < name_length + 1) return -EINVAL;
            memory_copy(value, name, name_length + 1);
            *length = name_length + 1;
            return 0;
        }
        return -ENOPROTOOPT;
    }
    if (level != SOL_IP) return -ENOPROTOOPT;
    switch (option) {
    case IP_TTL:          return inet_option_put_integer(value, length, options->time_to_live ? options->time_to_live : 64);
    case IP_TOS:          return inet_option_put_integer(value, length, options->type_of_service);
    case IP_PKTINFO:      return inet_option_put_integer(value, length, options->packet_information);
    case IP_RECVERR:      return inet_option_put_integer(value, length, options->receive_errors);
    case IP_MTU_DISCOVER: return inet_option_put_integer(value, length, options->path_mtu_discovery);
    default:              return -ENOPROTOOPT;
    }
}

int64_t inet_address_parse(const uint8_t *address, uint32_t length, ip4_t *ip, uint16_t *port, int *unspecified) {
    struct sockaddr_in parsed;
    *unspecified = 0;
    if (length >= sizeof(uint16_t)) {
        uint16_t family;
        memory_copy(&family, address, sizeof(family));
        if (family == AF_UNSPEC) { *unspecified = 1; *ip = 0; *port = 0; return 0; }
        if (family != AF_INET) return -EAFNOSUPPORT;
    }
    if (length < sizeof(struct sockaddr_in)) return -EINVAL;
    memory_copy(&parsed, address, sizeof(parsed));
    *ip = parsed.sin_addr;
    *port = ntohs(parsed.sin_port);
    return 0;
}

void inet_address_write(uint8_t *address, uint32_t *length, ip4_t ip, uint16_t port) {
    struct sockaddr_in written = { .sin_family = AF_INET, .sin_port = htons(port), .sin_addr = ip };
    memory_copy(address, &written, sizeof(written));
    *length = sizeof(written);
}

/* ── Datagram sockets: UDP and raw ───────────────────────────────────── */

static ipv4_send_options_t send_options_of(const datagram_socket_t *socket) {
    ipv4_send_options_t options = {
        .time_to_live = socket->options.time_to_live, .type_of_service = socket->options.type_of_service,
        .dont_fragment = socket->raw ? 0 : socket->options.path_mtu_discovery >= 2,
        .interface = network_interface_find(socket->options.bound_interface_index),
    };
    return options;
}

static void apply_udp_options(datagram_socket_t *socket) {
    udp_socket_t *udp = socket->udp;
    uint32_t flags = socket->options.socket_options;
    udp->options = ((flags & INET_OPTION_BROADCAST) ? UDP_OPTION_BROADCAST : 0) |
                   ((flags & INET_OPTION_REUSE_ADDRESS) ? UDP_OPTION_REUSE_ADDRESS : 0) |
                   ((flags & INET_OPTION_REUSE_PORT) ? UDP_OPTION_REUSE_PORT : 0) |
                   (socket->options.receive_errors ? UDP_OPTION_RECEIVE_ERRORS : 0);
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

static int datagram_poll(open_file_t *file) {
    datagram_socket_t *socket = file->private_data;
    int ready = POLLOUT;
    if (receive_queue_of(socket)->head || socket->read_shutdown) ready |= POLLIN;
    if (datagram_pending_error(socket)) ready |= POLLERR;
    return ready;
}

static int64_t datagram_bind(open_file_t *file, const uint8_t *address, uint32_t length) {
    datagram_socket_t *socket = file->private_data;
    ip4_t ip;
    uint16_t port;
    int unspecified;
    int64_t result = inet_address_parse(address, length, &ip, &port, &unspecified);
    if (result < 0) return result;
    if (socket->raw) {
        if (ip && !ipv4_address_is_local(ip)) return -EADDRNOTAVAIL;
        socket->raw->local_address = ip;
        return 0;
    }
    apply_udp_options(socket);
    return udp_socket_bind(socket->udp, ip, port);
}

static int64_t datagram_connect(open_file_t *file, const uint8_t *address, uint32_t length) {
    datagram_socket_t *socket = file->private_data;
    ip4_t ip;
    uint16_t port;
    int unspecified;
    int64_t result = inet_address_parse(address, length, &ip, &port, &unspecified);
    if (result < 0) return result;
    if (socket->raw) { socket->raw->remote_address = ip; return 0; }
    apply_udp_options(socket);
    if (!unspecified && !port) return -EINVAL;
    return udp_socket_connect(socket->udp, unspecified ? 0 : ip, unspecified ? 0 : port);
}

static int64_t datagram_send(open_file_t *file, socket_message_t *message, int flags) {
    (void)flags;
    datagram_socket_t *socket = file->private_data;
    ip4_t destination = 0;
    uint16_t port = 0;
    if (message->address_length) {
        int unspecified;
        int64_t result = inet_address_parse(message->address, message->address_length, &destination, &port, &unspecified);
        if (result < 0) return result;
        if (unspecified) destination = 0, port = 0;
        if (socket->udp && destination && !port) return -EINVAL;
    }
    if (socket->udp && socket->udp->pending_error) {
        int error = socket->udp->pending_error;
        socket->udp->pending_error = 0;
        return -error;
    }
    uint64_t length = socket_message_length(message);
    if (length > UDP_MAXIMUM_PAYLOAD + (socket->raw ? UDP_HEADER_LENGTH : 0)) return -EMSGSIZE;
    network_packet_t *packet = network_packet_allocate(NETWORK_PACKET_HEADROOM, (uint32_t)length);
    if (!packet) return -ENOBUFS;
    socket_message_gather(message, 0, packet->data, length);
    ipv4_send_options_t options = send_options_of(socket);
    int result;
    if (socket->raw) {
        result = raw_socket_send(socket->raw, packet, destination, &options);
    } else {
        apply_udp_options(socket);
        result = udp_socket_send(socket->udp, packet, destination, port, &options);
    }
    return result < 0 ? result : (int64_t)length;
}

static int64_t datagram_receive(open_file_t *file, socket_message_t *message, int flags) {
    datagram_socket_t *socket = file->private_data;
    int64_t waited = socket_wait(file, datagram_readable, flags, 0);
    if (waited < 0) return waited;
    if (socket->udp && socket->udp->pending_error) {
        int error = socket->udp->pending_error;
        socket->udp->pending_error = 0;
        return -error;
    }
    network_packet_queue_t *queue = receive_queue_of(socket);
    network_packet_t *packet = queue->head;
    if (!packet) return 0;   // shut down for reading
    uint64_t capacity = socket_message_length(message);
    uint64_t copied = socket_message_scatter(message, 0, packet->data, packet->length < capacity ? packet->length : capacity);
    if (copied < packet->length) message->flags |= MSG_TRUNC;
    inet_address_write(message->address, &message->address_length, packet->source_address, packet->source_port);
    if (socket->options.packet_information) {
        network_interface_t *interface = network_interface_find(packet->interface_index);
        struct in_pktinfo information = {
            .ipi_ifindex = packet->interface_index,
            .ipi_spec_dst = interface && interface->has_address ? interface->ipv4.address : packet->destination_address,
            .ipi_addr = packet->destination_address,
        };
        socket_message_put_control(message, SOL_IP, IP_PKTINFO, &information, sizeof(information));
    }
    int64_t result = (flags & MSG_TRUNC) ? (int64_t)packet->length : (int64_t)copied;
    if (!(flags & MSG_PEEK)) {
        network_packet_t *taken = socket->udp ? udp_socket_take(socket->udp) : network_packet_queue_take(queue);
        network_packet_free(taken);
    }
    return result;
}

static int64_t datagram_shutdown(open_file_t *file, int how) {
    datagram_socket_t *socket = file->private_data;
    if (how != SHUT_WR) socket->read_shutdown = 1;
    linux_io_notify();
    return socket->udp && !socket->udp->remote_port ? -ENOTCONN : 0;
}

static int64_t datagram_name(open_file_t *file, uint8_t *address, uint32_t *length, int peer) {
    datagram_socket_t *socket = file->private_data;
    if (socket->raw) {
        if (peer && !socket->raw->remote_address) return -ENOTCONN;
        inet_address_write(address, length, peer ? socket->raw->remote_address : socket->raw->local_address, 0);
        return 0;
    }
    if (peer && !socket->udp->remote_port) return -ENOTCONN;
    if (peer) inet_address_write(address, length, socket->udp->remote_address, socket->udp->remote_port);
    else inet_address_write(address, length, socket->udp->local_address, socket->udp->local_port);
    return 0;
}

static int64_t datagram_set_option(open_file_t *file, int level, int option, const uint8_t *value, uint32_t length) {
    datagram_socket_t *socket = file->private_data;
    if (socket->raw && level == SOL_IP && option == IP_HDRINCL) {
        int integer;
        int64_t result = inet_option_integer(value, length, &integer);
        if (result < 0) return result;
        socket->raw->header_included = integer != 0;
        return 0;
    }
    if (socket->raw && level == SOL_RAW && option == ICMP_FILTER) {
        if (socket->raw->protocol != IPPROTO_ICMP) return -EOPNOTSUPP;
        if (length < sizeof(uint32_t)) return -EINVAL;
        memory_copy(&socket->raw->icmp_filter, value, sizeof(uint32_t));
        return 0;
    }
    int64_t result = inet_options_set(&socket->options, level, option, value, length);
    if (result == 0 && socket->udp) apply_udp_options(socket);
    if (result == 0 && socket->raw) socket->raw->receive_buffer_limit = socket->options.receive_buffer;
    return result;
}

static int64_t datagram_get_option(open_file_t *file, int level, int option, uint8_t *value, uint32_t *length) {
    datagram_socket_t *socket = file->private_data;
    if (level == SOL_SOCKET && option == SO_ERROR) {
        int error = datagram_pending_error(socket);
        if (socket->udp) socket->udp->pending_error = 0;
        return inet_option_put_integer(value, length, error);
    }
    if (socket->raw && level == SOL_IP && option == IP_HDRINCL)
        return inet_option_put_integer(value, length, socket->raw->header_included);
    if (socket->raw && level == SOL_RAW && option == ICMP_FILTER) {
        if (*length < sizeof(uint32_t)) return -EINVAL;
        memory_copy(value, &socket->raw->icmp_filter, sizeof(uint32_t));
        *length = sizeof(uint32_t);
        return 0;
    }
    if (socket->udp && level == SOL_IP && option == IP_MTU) {
        if (!socket->udp->remote_port) return -ENOTCONN;
        ip4_t source;
        uint32_t mtu;
        if (ipv4_route_source(socket->udp->remote_address, NULL, &source, &mtu) < 0) return -ENOTCONN;
        return inet_option_put_integer(value, length, (int)mtu);
    }
    return inet_options_get(&socket->options, level, option, value, length);
}

static int64_t datagram_ioctl(open_file_t *file, uint64_t request, uint64_t argument) {
    datagram_socket_t *socket = file->private_data;
    if (request == FIONREAD) {
        // Linux reports the size of the next datagram, not the whole queue.
        if (!user_range_valid(argument, sizeof(int32_t))) return -EFAULT;
        network_packet_t *next = receive_queue_of(socket)->head;
        *(int32_t *)argument = next ? (int32_t)next->length : 0;
        return 0;
    }
    return network_interface_ioctl(request, argument);
}

static void datagram_release(open_file_t *file) {
    datagram_socket_t *socket = file->private_data;
    if (socket->udp) udp_socket_destroy(socket->udp);
    if (socket->raw) raw_socket_destroy(socket->raw);
    kfree(socket);
}

static const socket_family_operations_t datagram_family = {
    .bind = datagram_bind, .connect = datagram_connect, .send = datagram_send, .receive = datagram_receive,
    .shutdown = datagram_shutdown, .name = datagram_name, .set_option = datagram_set_option, .get_option = datagram_get_option,
};

static const file_operations_t datagram_operations = {
    .read = socket_file_read, .write = socket_file_write, .poll = datagram_poll, .ioctl = datagram_ioctl,
    .release = datagram_release,
};

static int datagram_socket_create(int type, int protocol, uint32_t status_flags, open_file_t **file) {
    datagram_socket_t *socket = kmalloc(sizeof(datagram_socket_t));
    if (!socket) return -ENOMEM;
    memory_set(socket, 0, sizeof(datagram_socket_t));
    socket->common.family = &datagram_family;
    socket->common.domain = AF_INET;
    socket->common.type = type;
    socket->common.protocol = protocol;
    inet_options_initialize(&socket->options, SOCKET_MAXIMUM_BUFFER, SOCKET_MAXIMUM_BUFFER);
    if (type == SOCK_RAW) {
        socket->raw = raw_socket_create((uint8_t)protocol);
        socket->raw->header_included = protocol == IPPROTO_RAW;
    } else {
        socket->udp = udp_socket_create();
    }
    if (!socket->raw && !socket->udp) { kfree(socket); return -ENOMEM; }
    *file = socket_file_create(&datagram_operations, &socket->common, status_flags);
    if (!*file) { datagram_release(&(open_file_t){ .private_data = socket }); return -ENOMEM; }
    return 0;
}

int inet_socket_create(int type, int protocol, uint32_t status_flags, open_file_t **file) {
    switch (type) {
    case SOCK_STREAM:
        if (protocol && protocol != IPPROTO_TCP) return -EPROTONOSUPPORT;
        return tcp_socket_create(status_flags, file);
    case SOCK_DGRAM:
        // ICMP "ping" sockets are refused as with Linux's default net.ipv4.ping_group_range ("1 0").
        if (protocol == IPPROTO_ICMP) return -EACCES;
        if (protocol && protocol != IPPROTO_UDP) return -EPROTONOSUPPORT;
        return datagram_socket_create(SOCK_DGRAM, IPPROTO_UDP, status_flags, file);
    case SOCK_RAW:
        if (protocol <= 0 || protocol > 255) return -EPROTONOSUPPORT;
        return datagram_socket_create(SOCK_RAW, protocol, status_flags, file);
    default:
        return -ESOCKTNOSUPPORT;
    }
}
