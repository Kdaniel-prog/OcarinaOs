/* kernel/compatibility/linux/network/inet/tcp_socket.c — AF_INET and AF_INET6 SOCK_STREAM sockets on kernel/net/tcp (see docs/kernel/linux-abi.md, "Sockets"). */
#include "inet_socket.h"
#include "net/tcp/tcp.h"
#include "net/core/network_lock.h"
#include "mm/heap/heap.h"

#define TCP_NODELAY        1
#define TCP_MAXSEG         2
#define TCP_CORK           3
#define TCP_KEEPIDLE       4
#define TCP_KEEPINTVL      5
#define TCP_KEEPCNT        6
#define TCP_INFO           11
#define TCP_QUICKACK       12
#define TCP_DEFAULT_BUFFER 131072
#define SOMAXCONN          4096
_Static_assert(sizeof(struct tcp_info) <= SOCKET_OPTION_MAXIMUM, "TCP_INFO must fit a socket option");

typedef struct {
    socket_common_t   common;
    inet_options_t    options;
    tcp_connection_t *connection;
} tcp_socket_t;

static const file_operations_t tcp_operations;
static const socket_family_operations_t tcp_family;

static int connecting(const tcp_connection_t *connection) {
    tcp_state_t state = tcp_state(connection);
    return state == TCP_SYN_SENT || state == TCP_SYN_RECEIVED;
}

static int can_send_data(const tcp_connection_t *connection) {
    tcp_state_t state = tcp_state(connection);
    return state == TCP_ESTABLISHED || state == TCP_CLOSE_WAIT;
}

static void synchronize_settings(tcp_socket_t *socket) {
    tcp_settings_t *settings = tcp_connection_settings(socket->connection);
    settings->receive_buffer = socket->options.receive_buffer;
    settings->send_buffer = socket->options.send_buffer;
    settings->time_to_live = socket->options.ipv6 ? socket->options.hop_limit : socket->options.time_to_live;
    settings->type_of_service = socket->options.ipv6 ? socket->options.traffic_class : socket->options.type_of_service;
    settings->v6only = socket->options.v6only;
    settings->keepalive = (socket->options.socket_options & INET_OPTION_KEEPALIVE) != 0;
    settings->reuse_address = (socket->options.socket_options & INET_OPTION_REUSE_ADDRESS) != 0;
    settings->reuse_port = (socket->options.socket_options & INET_OPTION_REUSE_PORT) != 0;
    settings->bound_interface_index = socket->options.bound_interface_index;
    tcp_settings_changed(socket->connection);
}

static int ready_connected(open_file_t *file) {
    tcp_socket_t *socket = file->private_data;
    return !connecting(socket->connection);
}

static int ready_readable(open_file_t *file) {
    tcp_connection_t *connection = ((tcp_socket_t *)file->private_data)->connection;
    return tcp_readable_bytes(connection) || tcp_receive_finished(connection) || tcp_error(connection) ||
           tcp_state(connection) == TCP_CLOSED;
}

static int ready_writable(open_file_t *file) {
    tcp_connection_t *connection = ((tcp_socket_t *)file->private_data)->connection;
    return tcp_send_space(connection) > 0 || tcp_error(connection) || tcp_send_shut_down(connection) ||
           (!can_send_data(connection) && !connecting(connection));
}

static int ready_accept(open_file_t *file) {
    tcp_connection_t *connection = ((tcp_socket_t *)file->private_data)->connection;
    return tcp_accept_pending(connection) || tcp_state(connection) != TCP_LISTEN;
}

/* The same mask Linux tcp_poll computes. */
static int poll_mask(tcp_connection_t *connection) {
    tcp_state_t state = tcp_state(connection);
    if (state == TCP_LISTEN) return tcp_accept_pending(connection) ? POLLIN | POLLRDNORM : 0;
    int mask = 0;
    if (tcp_error(connection)) mask |= POLLERR;
    int receive_finished = tcp_receive_finished(connection);
    if (state == TCP_CLOSED || (receive_finished && tcp_send_shut_down(connection))) mask |= POLLHUP;
    if (receive_finished) mask |= POLLIN | POLLRDNORM | POLLRDHUP;
    if (connecting(connection)) return mask;
    if (tcp_readable_bytes(connection)) mask |= POLLIN | POLLRDNORM;
    if (tcp_send_shut_down(connection) || tcp_send_space(connection) >= (int)(tcp_send_buffer(connection) / 3))
        mask |= POLLOUT | POLLWRNORM;
    return mask;
}

static int tcp_poll(open_file_t *file, poll_table_t *table) {
    tcp_socket_t *socket = file->private_data;
    poll_wait(table, &socket->common.queue);
    network_lock_acquire();
    int mask = poll_mask(socket->connection);
    network_lock_release();
    return mask;
}

static uint64_t gather(void *context, uint64_t offset, void *kernel_memory, uint64_t length) {
    return socket_message_gather(context, offset, kernel_memory, length);
}

static uint64_t scatter(void *context, uint64_t offset, void *kernel_memory, uint64_t length) {
    return socket_message_scatter(context, offset, kernel_memory, length);
}

static int64_t tcp_socket_bind(open_file_t *file, const socket_address_t *address) {
    tcp_socket_t *socket = file->private_data;
    inet_endpoint_t endpoint;
    int64_t result = inet_address_parse(address, &socket->options, &endpoint);
    if (result < 0) return result;
    if (endpoint.unspecified) return -EAFNOSUPPORT;
    synchronize_settings(socket);
    result = tcp_bind(socket->connection, &endpoint.address, endpoint.port);
    if (result == 0) socket->options.bound = 1;
    return result;
}

static int64_t tcp_socket_connect(open_file_t *file, const socket_address_t *address) {
    tcp_socket_t *socket = file->private_data;
    inet_endpoint_t endpoint;
    int64_t result = inet_address_parse(address, &socket->options, &endpoint);
    if (result < 0) return result;
    if (endpoint.unspecified) return tcp_state(socket->connection) == TCP_CLOSED ? 0 : -EISCONN;
    if (tcp_state(socket->connection) == TCP_CLOSED && tcp_error(socket->connection))
        return -tcp_take_error(socket->connection);   // a nonblocking connect that failed meanwhile
    if (tcp_state(socket->connection) == TCP_LISTEN) return -EISCONN;
    synchronize_settings(socket);
    if (endpoint.scope_id && !socket->options.bound_interface_index) {
        if (!network_interface_find((int)endpoint.scope_id)) return -ENODEV;
        tcp_connection_settings(socket->connection)->bound_interface_index = (int)endpoint.scope_id;
    }
    result = tcp_connect(socket->connection, &endpoint.address, endpoint.port);
    if (result < 0) return result;
    socket->options.bound = 1;
    result = socket_wait(file, ready_connected, 0, 1);
    if (result == -EAGAIN) return -EINPROGRESS;
    if (result < 0) return result;
    if (tcp_state(socket->connection) == TCP_CLOSED) return -tcp_take_error(socket->connection);
    return 0;
}

static int64_t tcp_socket_listen(open_file_t *file, int backlog) {
    tcp_socket_t *socket = file->private_data;
    synchronize_settings(socket);
    if (backlog > SOMAXCONN || backlog < 0) backlog = SOMAXCONN;
    int64_t result = tcp_listen(socket->connection, backlog);
    if (result == 0) socket->options.bound = 1;
    return result;
}

static int64_t tcp_socket_accept(open_file_t *file, uint32_t status_flags, open_file_t **accepted, socket_address_t *peer) {
    tcp_socket_t *listener = file->private_data;
    if (tcp_state(listener->connection) != TCP_LISTEN) return -EINVAL;
    int64_t result = socket_wait(file, ready_accept, 0, 0);
    if (result < 0) return result;
    tcp_connection_t *connection = tcp_accept(listener->connection);
    if (!connection) return -EINVAL;
    tcp_socket_t *socket = kmalloc(sizeof(tcp_socket_t));
    if (!socket) { tcp_close(connection); tcp_connection_release(connection); return -ENOMEM; }
    *socket = *listener;
    socket->common.queue = (linux_wait_queue_t){ 0 };
    socket->connection = connection;
    *accepted = socket_file_create(&tcp_operations, &socket->common, status_flags);
    if (!*accepted) { tcp_close(connection); tcp_connection_release(connection); kfree(socket); return -ENOMEM; }
    tcp_set_wait_queue(connection, &socket->common.queue);
    inet_endpoint_t remote = { .scope_id = (uint32_t)tcp_connection_settings(connection)->bound_interface_index };
    tcp_remote_address(connection, &remote.address, &remote.port);
    inet_address_write(peer, &socket->options, &remote);
    return 0;
}

static int64_t tcp_socket_send(open_file_t *file, socket_message_t *message, int flags) {
    tcp_socket_t *socket = file->private_data;
    tcp_connection_t *connection = socket->connection;
    if (flags & MSG_OOB) return -EOPNOTSUPP;
    if (connecting(connection)) {
        int64_t waited = socket_wait(file, ready_connected, flags, 1);
        if (waited < 0) return waited;
    }
    uint64_t length = socket_message_length(message), total = 0;
    while (total < length) {
        int64_t sent = tcp_send(connection, &(tcp_buffer_t){ gather, message, total, length - total });
        if (sent < 0) {
            if (total) return (int64_t)total;
            if (sent == -EPIPE && !(flags & MSG_NOSIGNAL)) socket_broken_pipe();
            return sent;
        }
        total += (uint64_t)sent;
        if (total == length) break;
        int64_t waited = socket_wait(file, ready_writable, flags, 1);
        if (waited < 0) return total ? (int64_t)total : waited;
    }
    if (!length && !can_send_data(connection)) return tcp_was_connected(connection) ? -EPIPE : -ENOTCONN;
    return (int64_t)total;
}

static int64_t tcp_socket_receive(open_file_t *file, socket_message_t *message, int flags) {
    tcp_socket_t *socket = file->private_data;
    tcp_connection_t *connection = socket->connection;
    if (flags & MSG_OOB) return -EINVAL;
    tcp_state_t state = tcp_state(connection);
    if (state == TCP_LISTEN || (state == TCP_CLOSED && !tcp_was_connected(connection) && !tcp_error(connection))) return -ENOTCONN;
    uint64_t length = socket_message_length(message), total = 0;
    if (!length) return 0;
    for (;;) {
        int64_t waited = socket_wait(file, ready_readable, total ? flags | MSG_DONTWAIT : flags, 0);
        if (waited < 0) return total ? (int64_t)total : waited;
        uint64_t copied = tcp_receive_data(connection, &(tcp_buffer_t){ scatter, message, total, length - total }, (flags & MSG_PEEK) != 0);
        total += copied;
        if (!copied) {
            if (total) return (int64_t)total;
            if (tcp_readable_bytes(connection)) return -EFAULT;
            return tcp_error(connection) ? -tcp_take_error(connection) : 0;
        }
        if (total == length || !(flags & MSG_WAITALL) || (flags & MSG_PEEK)) return (int64_t)total;
        if (tcp_receive_finished(connection) && !tcp_readable_bytes(connection)) return (int64_t)total;
        int64_t more = socket_wait(file, ready_readable, flags, 0);
        if (more < 0) return (int64_t)total;
    }
}

static int64_t tcp_socket_shutdown(open_file_t *file, int how) {
    tcp_socket_t *socket = file->private_data;
    return tcp_shutdown(socket->connection, how != SHUT_WR, how != SHUT_RD);
}

static int64_t tcp_socket_name(open_file_t *file, socket_address_t *address, int peer) {
    tcp_socket_t *socket = file->private_data;
    inet_endpoint_t endpoint = { .scope_id = (uint32_t)tcp_connection_settings(socket->connection)->bound_interface_index };
    if (peer) {
        tcp_state_t state = tcp_state(socket->connection);
        if (state == TCP_CLOSED || state == TCP_LISTEN || state == TCP_SYN_SENT) return -ENOTCONN;
        tcp_remote_address(socket->connection, &endpoint.address, &endpoint.port);
    } else {
        tcp_local_address(socket->connection, &endpoint.address, &endpoint.port);
    }
    inet_address_write(address, &socket->options, &endpoint);
    return 0;
}

static int64_t tcp_socket_set_option(open_file_t *file, const socket_option_t *option) {
    tcp_socket_t *socket = file->private_data;
    tcp_settings_t *settings = tcp_connection_settings(socket->connection);
    if (option->level == SOL_SOCKET && option->name == SO_LINGER) {
        struct linger linger;
        if (option->length < sizeof(linger)) return -EINVAL;
        memory_copy(&linger, option->value, sizeof(linger));
        settings->linger_abort = linger.l_onoff && !linger.l_linger;
        return 0;
    }
    if (option->level != SOL_TCP) {
        int64_t result = inet_options_set(&socket->options, option);
        if (result == 0 && option->level == SOL_SOCKET) {
            // Linux SOCK_RCVBUF_LOCK / SOCK_SNDBUF_LOCK: a sized buffer is no longer auto-tuned.
            if (option->name == SO_RCVBUF || option->name == SO_RCVBUFFORCE) settings->receive_buffer_locked = 1;
            if (option->name == SO_SNDBUF || option->name == SO_SNDBUFFORCE) settings->send_buffer_locked = 1;
        }
        if (result == 0) synchronize_settings(socket);
        return result;
    }
    int integer;
    int64_t result = socket_option_integer(option, &integer);
    if (result < 0) return result;
    switch (option->name) {
    case TCP_NODELAY:  settings->no_delay = integer != 0; break;
    case TCP_CORK:     settings->cork = integer != 0; break;
    case TCP_QUICKACK: break;   // every segment is acknowledged at once, which is quick-ACK mode
    case TCP_MAXSEG:
        if (integer && (integer < 88 || integer > 65495)) return -EINVAL;
        settings->user_mss = (uint16_t)integer;
        break;
    case TCP_KEEPIDLE:
    case TCP_KEEPINTVL:
        if (integer < 1 || integer > 32767) return -EINVAL;
        if (option->name == TCP_KEEPIDLE) settings->keepalive_idle_seconds = (uint32_t)integer;
        else settings->keepalive_interval_seconds = (uint32_t)integer;
        break;
    case TCP_KEEPCNT:
        if (integer < 1 || integer > 127) return -EINVAL;
        settings->keepalive_probes = (uint32_t)integer;
        break;
    default:
        return -ENOPROTOOPT;
    }
    tcp_settings_changed(socket->connection);
    return 0;
}

static int64_t tcp_socket_get_option(open_file_t *file, socket_option_t *option) {
    tcp_socket_t *socket = file->private_data;
    tcp_connection_t *connection = socket->connection;
    tcp_settings_t *settings = tcp_connection_settings(connection);
    if (option->level == SOL_SOCKET) {
        switch (option->name) {
        case SO_ERROR:      return socket_option_put_integer(option, tcp_take_error(connection));
        case SO_ACCEPTCONN: return socket_option_put_integer(option, tcp_state(connection) == TCP_LISTEN);
        case SO_RCVBUF:     return socket_option_put_integer(option, (int)tcp_receive_buffer(connection));
        case SO_SNDBUF:     return socket_option_put_integer(option, (int)tcp_send_buffer(connection));
        case SO_LINGER: {
            struct linger linger = { settings->linger_abort, 0 };
            if (option->length < sizeof(linger)) return -EINVAL;
            memory_copy(option->value, &linger, sizeof(linger));
            option->length = sizeof(linger);
            return 0;
        }
        default: break;
        }
    }
    if (option->level != SOL_TCP) return inet_options_get(&socket->options, option);
    switch (option->name) {
    case TCP_NODELAY:   return socket_option_put_integer(option, settings->no_delay);
    case TCP_CORK:      return socket_option_put_integer(option, settings->cork);
    case TCP_QUICKACK:  return socket_option_put_integer(option, 1);
    case TCP_MAXSEG:    return socket_option_put_integer(option, (int)tcp_maximum_segment_size(connection));
    case TCP_KEEPIDLE:  return socket_option_put_integer(option, (int)settings->keepalive_idle_seconds);
    case TCP_KEEPINTVL: return socket_option_put_integer(option, (int)settings->keepalive_interval_seconds);
    case TCP_KEEPCNT:   return socket_option_put_integer(option, (int)settings->keepalive_probes);
    case TCP_INFO: {
        struct tcp_info info;
        tcp_get_info(connection, &info);
        if (option->length > sizeof(info)) option->length = sizeof(info);
        memory_copy(option->value, &info, option->length);
        return 0;
    }
    default:            return -ENOPROTOOPT;
    }
}

static int64_t tcp_socket_ioctl(open_file_t *file, uint64_t request, uint64_t argument) {
    tcp_socket_t *socket = file->private_data;
    if (request == FIONREAD) {
        network_lock_acquire();
        int listening = tcp_state(socket->connection) == TCP_LISTEN;
        int32_t readable = (int32_t)tcp_readable_bytes(socket->connection);
        network_lock_release();
        return listening ? -EINVAL : put_user(readable, argument);
    }
    return network_interface_ioctl(request, argument);
}

static void tcp_socket_release(open_file_t *file) {
    tcp_socket_t *socket = file->private_data;
    network_lock_acquire();
    tcp_set_wait_queue(socket->connection, NULL);
    tcp_close(socket->connection);
    tcp_connection_release(socket->connection);
    network_lock_release();
    kfree(socket);
}

static const socket_family_operations_t tcp_family = {
    .bind = tcp_socket_bind, .connect = tcp_socket_connect, .listen = tcp_socket_listen, .accept = tcp_socket_accept,
    .send = tcp_socket_send, .receive = tcp_socket_receive, .shutdown = tcp_socket_shutdown, .name = tcp_socket_name,
    .set_option = tcp_socket_set_option, .get_option = tcp_socket_get_option, .network_stack = 1,
};

static const file_operations_t tcp_operations = {
    .read = socket_file_read, .write = socket_file_write, .poll = tcp_poll, .ioctl = tcp_socket_ioctl,
    .release = tcp_socket_release, .lock_free = 1,
};

int tcp_socket_create(int ipv6, uint32_t status_flags, open_file_t **file) {
    tcp_socket_t *socket = kmalloc(sizeof(tcp_socket_t));
    if (!socket) return -ENOMEM;
    memory_set(socket, 0, sizeof(tcp_socket_t));
    socket->common.family = &tcp_family;
    socket->common.domain = ipv6 ? AF_INET6 : AF_INET;
    socket->common.type = SOCK_STREAM;
    socket->common.protocol = IPPROTO_TCP;
    inet_options_initialize(&socket->options, ipv6, TCP_DEFAULT_BUFFER, TCP_DEFAULT_BUFFER);
    tcp_settings_t settings = {
        .receive_buffer = TCP_DEFAULT_BUFFER, .send_buffer = TCP_DEFAULT_BUFFER, .ipv6 = ipv6,
        .keepalive_idle_seconds = 7200, .keepalive_interval_seconds = 75, .keepalive_probes = 9,
    };
    socket->connection = tcp_connection_create(&settings);
    if (!socket->connection) { kfree(socket); return -ENOMEM; }
    tcp_set_wait_queue(socket->connection, &socket->common.queue);
    *file = socket_file_create(&tcp_operations, &socket->common, status_flags);
    if (!*file) { tcp_connection_release(socket->connection); kfree(socket); return -ENOMEM; }
    return 0;
}
