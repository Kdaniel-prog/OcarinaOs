#include "task.h"
#include "unix_socket.h"
#include "../../kernel/mm/heap.h"
#include "../../kernel/mm/vmm.h"
#include "../../kernel/net/socket/socket.h"
#include "../../kernel/net/tcp/tcp.h"
#include "../../kernel/net/core/net.h"
#include <stddef.h>

extern volatile uint64_t tick_count;

#define CONNECT_TIMEOUT_TICKS 1000
#define SOCKET_ADDRESS_FAMILY_SIZE sizeof(uint16_t)
#define SOCKET_ADDRESS_STORAGE_SIZE 128           /* sizeof(struct sockaddr_storage) */
#define SOCKET_CONTROL_MAXIMUM   (128 * 1024)     /* Linux optmem_max default: larger control data gets ENOBUFS */
#define SOCKET_BOUNCE_SIZE       4096             /* payload moves between user memory and a socket in chunks of this size */
#define SOCKET_SMALL_VECTOR_COUNT 8               /* Linux UIO_FASTIOV: shorter iovec arrays stay on the stack */
#define UIO_MAXIOV               1024
#define SCM_MAX_FD               253
#define MAX_RW_COUNT             0x7FFFF000ULL    /* Linux caps one transfer at INT_MAX rounded down to a page */
#define AF_UNSPEC                0
#define INADDR_ANY               0
#define EMSGSIZE                 90
#define EOPNOTSUPP               95
#define ENOBUFS                  105

/* ── AF_UNIX stream sockets ──────────────────────────────────────────── */

static uint32_t ring_used(const unix_sock_t *socket) {
    return (socket->rx_tail + UNIX_BUF_SZ - socket->rx_head) % UNIX_BUF_SZ;
}

static uint32_t ring_free(const unix_sock_t *socket) { return UNIX_BUF_SZ - 1 - ring_used(socket); }

static uint32_t ring_peek(const unix_sock_t *socket, uint8_t *buffer, uint32_t length) {
    uint32_t available = ring_used(socket);
    if (length > available) length = available;
    for (uint32_t index = 0; index < length; index++) buffer[index] = socket->rx_buf[(socket->rx_head + index) % UNIX_BUF_SZ];
    return length;
}

static int unix_peer_finished(const unix_sock_t *socket) {
    return socket->state == SOCK_ST_DISCONNECTED || (socket->peer && socket->peer->write_shutdown);
}

static int unix_poll(open_file_t *file, poll_table_t *table) {
    unix_sock_t *socket = file->private_data;
    poll_wait(table, &socket->queue);
    if (socket->state == SOCK_ST_LISTENING) return socket->aq_head != socket->aq_tail ? POLLIN : 0;
    if (socket->state == SOCK_ST_UNBOUND) return POLLOUT | POLLHUP;
    int ready = 0;
    if (ring_used(socket)) ready |= POLLIN;
    if (unix_peer_finished(socket)) ready |= POLLIN | POLLHUP;
    if (socket->peer && ring_free(socket->peer)) ready |= POLLOUT;
    if (socket->state == SOCK_ST_DISCONNECTED) ready |= POLLERR;
    return ready;
}

static int64_t unix_receive(open_file_t *file, void *buffer, uint64_t count, int peek) {
    unix_sock_t *socket = file->private_data;
    if (socket->state != SOCK_ST_CONNECTED && socket->state != SOCK_ST_DISCONNECTED) return -ENOTCONN;
    if (!count) return 0;
    int result = file_wait_ready(file, POLLIN);
    if (result < 0) return result;
    if (count > UNIX_BUF_SZ) count = UNIX_BUF_SZ;
    int64_t received = peek ? (int64_t)ring_peek(socket, buffer, (uint32_t)count)
                            : unix_rx_pop(socket, buffer, (uint32_t)count);
    return received;
}

static int64_t unix_send(open_file_t *file, const void *buffer, uint64_t count, int no_signal) {
    unix_sock_t *socket = file->private_data;
    const uint8_t *source = buffer;
    uint64_t sent = 0;
    if (socket->state != SOCK_ST_CONNECTED && socket->state != SOCK_ST_DISCONNECTED) return -ENOTCONN;
    while (sent < count) {
        if (!socket->peer || socket->write_shutdown) {
            if (!no_signal) {
                signal_information_t information = { .code = SI_USER, .sender_pid = linux_pid(linux_current_process()) };
                signal_send_thread(linux_current_thread(), SIGPIPE, &information);
            }
            return sent ? (int64_t)sent : -EPIPE;
        }
        int result = file_wait_ready(file, POLLOUT);
        if (result < 0) return sent ? (int64_t)sent : result;
        if (!socket->peer) continue;
        uint64_t chunk = count - sent;
        if (chunk > UNIX_BUF_SZ) chunk = UNIX_BUF_SZ;
        sent += (uint64_t)unix_rx_push(socket->peer, source + sent, (uint32_t)chunk);
    }
    return (int64_t)sent;
}

static int64_t unix_read(open_file_t *file, void *buffer, uint64_t count)         { return unix_receive(file, buffer, count, 0); }
static int64_t unix_write(open_file_t *file, const void *buffer, uint64_t count)  { return unix_send(file, buffer, count, 0); }

static int64_t unix_ioctl(open_file_t *file, uint64_t request, uint64_t argument) {
    if (request != FIONREAD) return -ENOTTY;
    return put_user((int32_t)ring_used(file->private_data), argument);
}

static void unix_release(open_file_t *file) {
    unix_sock_t *socket = file->private_data;
    if (socket->peer) {
        socket->peer->state = SOCK_ST_DISCONNECTED;
        socket->peer->peer  = NULL;
        unix_sock_wake(socket->peer, POLLIN | POLLHUP | POLLERR);
    }
    if (socket->state == SOCK_ST_LISTENING) {
        while (socket->aq_head != socket->aq_tail) {
            unix_sock_t *pending = socket->accept_q[socket->aq_head];
            socket->aq_head = (socket->aq_head + 1) % UNIX_ACCEPT_Q;
            if (pending->peer) {
                pending->peer->state = SOCK_ST_DISCONNECTED;
                pending->peer->peer  = NULL;
                unix_sock_wake(pending->peer, POLLIN | POLLHUP | POLLERR);
            }
            unix_sock_free(pending);
        }
    }
    unix_sock_free(socket);
}

static const file_operations_t unix_operations = {
    .read = unix_read, .write = unix_write, .poll = unix_poll,
    .ioctl = unix_ioctl, .release = unix_release,
};

static open_file_t *unix_file_create(unix_sock_t *socket, uint32_t status_flags) {
    open_file_t *file = open_file_create(&unix_operations, O_RDWR | status_flags, VFS_TYPE_SOCK);
    if (!file) return NULL;
    file->private_data = socket;
    socket->has_file = 1;
    return file;
}

/* ── AF_INET sockets on the kernel TCP stack ─────────────────────────── */

static int inet_poll(open_file_t *file, poll_table_t *table) {
    net_sock_t *socket = file->private_data;
    poll_wait(table, &socket->queue);
    if (!socket->pcb) return POLLOUT;
    int ready = 0;
    if (tcp_rx_available(socket->pcb) > 0) ready |= POLLIN;
    if (tcp_established(socket->pcb)) ready |= POLLOUT;
    return ready;
}

static int64_t inet_read(open_file_t *file, void *buffer, uint64_t count) {
    net_sock_t *socket = file->private_data;
    if (!socket->pcb) return -ENOTCONN;
    int result = file_wait_ready(file, POLLIN);
    if (result < 0) return result;
    int received = tcp_read(socket->pcb, buffer, (uint32_t)count);
    return received > 0 ? received : -EAGAIN;
}

static int64_t inet_write(open_file_t *file, const void *buffer, uint64_t count) {
    net_sock_t *socket = file->private_data;
    if (!socket->pcb || !tcp_established(socket->pcb)) return -ENOTCONN;
    int sent = tcp_write(socket->pcb, buffer, (uint32_t)count);
    return sent >= 0 ? sent : -EAGAIN;
}

/* Network thread: the connection got data, a new connection or a state change. */
static void inet_notify(void *context) {
    linux_wait_queue_wake(&((net_sock_t *)context)->queue, LINUX_WAKE_ALL);
}

static void inet_attach(net_sock_t *socket, struct tcp_pcb *pcb) {
    socket->pcb = pcb;
    if (pcb) tcp_set_notify(pcb, inet_notify, socket);
}

static void inet_detach(net_sock_t *socket) {
    tcp_set_notify(socket->pcb, NULL, NULL);
    tcp_close(socket->pcb);
    socket->pcb = NULL;
}

static void inet_release(open_file_t *file) {
    net_sock_t *socket = file->private_data;
    if (socket->pcb) inet_detach(socket);
    net_sock_free(socket);
}

static const file_operations_t inet_operations = {
    .read = inet_read, .write = inet_write, .poll = inet_poll,
    .release = inet_release,
};

static open_file_t *inet_file_create(net_sock_t *socket, uint32_t status_flags) {
    open_file_t *file = open_file_create(&inet_operations, O_RDWR | status_flags, VFS_TYPE_SOCK);
    if (file) file->private_data = socket;
    return file;
}

/* ── Syscalls ────────────────────────────────────────────────────────── */

static open_file_t *socket_file(int64_t fd, int64_t *error) {
    open_file_t *file = fd_get(linux_current_process()->files, (int)fd);
    if (!file) { *error = -EBADF; return NULL; }
    if (file->operations != &unix_operations && file->operations != &inet_operations) { *error = -ENOTSOCK; return NULL; }
    return file;
}

static int install_socket(open_file_t *file, uint64_t type) {
    return fd_install(linux_current_process()->files, file, 0, (type & SOCK_CLOEXEC) != 0);
}

static int64_t sys_socket(uint64_t domain, uint64_t type, uint64_t protocol) {
    (void)protocol;
    uint64_t kind = type & SOCK_TYPE_MASK;
    uint32_t status = (uint32_t)type & O_NONBLOCK;
    if (domain == AF_UNIX) {
        if (kind != SOCK_STREAM) return -EPROTONOSUPPORT;
        unix_sock_t *socket = unix_sock_alloc();
        if (!socket) return -ENOMEM;
        open_file_t *file = unix_file_create(socket, status);
        if (!file) { unix_sock_free(socket); return -ENOMEM; }
        return install_socket(file, type);
    }
    if (domain == AF_INET) {
        if (kind != SOCK_STREAM && kind != SOCK_DGRAM) return -EPROTONOSUPPORT;
        net_sock_t *socket = net_sock_alloc((int)kind);
        if (!socket) return -ENOMEM;
        socket->nonblock = status != 0;
        open_file_t *file = inet_file_create(socket, status);
        if (!file) { net_sock_free(socket); return -ENOMEM; }
        return install_socket(file, type);
    }
    return -EAFNOSUPPORT;
}


static int64_t sys_socketpair(uint64_t domain, uint64_t type, uint64_t protocol, uint64_t pair_address) {
    (void)protocol;
    if (domain != AF_UNIX) return -EAFNOSUPPORT;
    if ((type & SOCK_TYPE_MASK) != SOCK_STREAM) return -EPROTONOSUPPORT;
    unix_sock_t *first = unix_sock_alloc();
    unix_sock_t *second = unix_sock_alloc();
    open_file_t *first_file = first ? unix_file_create(first, (uint32_t)type & O_NONBLOCK) : NULL;
    open_file_t *second_file = second ? unix_file_create(second, (uint32_t)type & O_NONBLOCK) : NULL;
    if (!first_file || !second_file) {
        if (first_file) open_file_release(first_file); else unix_sock_free(first);
        if (second_file) open_file_release(second_file); else unix_sock_free(second);
        return -ENOMEM;
    }
    first->state = second->state = SOCK_ST_CONNECTED;
    first->peer = second;
    second->peer = first;
    fd_table_t *files = linux_current_process()->files;
    int first_fd = install_socket(first_file, type);
    if (first_fd < 0) { open_file_release(second_file); return first_fd; }
    int second_fd = install_socket(second_file, type);
    if (second_fd < 0) { fd_close(files, first_fd); return second_fd; }
    int32_t pair[2] = { first_fd, second_fd };
    if (copy_to_user(pair_address, pair, sizeof(pair)) < 0) {
        fd_close(files, first_fd);
        fd_close(files, second_fd);
        return -EFAULT;
    }
    return 0;
}

/* ── Socket addresses (Linux move_addr_to_kernel / move_addr_to_user) ── */

typedef union {
    uint16_t           family;
    struct sockaddr_in inet;
    struct sockaddr_un local;
    uint8_t            bytes[SOCKET_ADDRESS_STORAGE_SIZE];
} socket_address_t;

static int socket_address_from_user(socket_address_t *address, uint64_t user_address, uint64_t length) {
    if ((uint32_t)length > sizeof(*address)) return -EINVAL;   /* addrlen is an int: negative values are huge here */
    return copy_from_user(address, user_address, (uint32_t)length);
}

/* Reports the full length but copies at most the caller's capacity, as Linux does. */
static int socket_address_store(const socket_address_t *address, int32_t length, uint64_t user_address,
                                int32_t capacity, uint64_t user_length_address) {
    if (capacity > length) capacity = length;
    if (capacity >= 0 && put_user(length, user_length_address) < 0) return -EFAULT;
    if (!capacity) return 0;
    if (capacity < 0) return -EINVAL;
    return copy_to_user(user_address, address, (uint64_t)capacity);
}

static int socket_address_to_user(const socket_address_t *address, int32_t length, uint64_t user_address,
                                  uint64_t user_length_address) {
    int32_t capacity;
    if (get_user(capacity, user_length_address) < 0) return -EFAULT;
    return socket_address_store(address, length, user_address, capacity, user_length_address);
}

static uint16_t byte_swap_16(uint16_t value) { return (uint16_t)((value >> 8) | (value << 8)); }

/* The socket's own address, or its peer's (Linux getname); returns the length or -ENOTCONN. */
static int socket_address_build(open_file_t *file, int peer, socket_address_t *address) {
    memory_set(address, 0, sizeof(*address));
    if (file->operations == &inet_operations) {
        net_sock_t *socket = file->private_data;
        address->inet.sin_family = AF_INET;
        address->inet.sin_addr   = socket->bind_ip;
        address->inet.sin_port   = byte_swap_16(socket->bind_port);
        return sizeof(struct sockaddr_in);
    }
    unix_sock_t *socket = file->private_data;
    if (peer && !socket->peer) return -ENOTCONN;
    const char *path = peer ? socket->peer->path : socket->path;
    address->local.sun_family = AF_UNIX;
    string_copy(address->local.sun_path, path, sizeof(address->local.sun_path));
    return (int)(SOCKET_ADDRESS_FAMILY_SIZE + (path[0] ? string_length(path) + 1 : 0));
}

/* Socket path in the kernel namespace: absolute file path, or "@name" for the abstract namespace. */
static int unix_address_path(const socket_address_t *address, uint64_t length, char *path) {
    if (length <= SOCKET_ADDRESS_FAMILY_SIZE || length > sizeof(struct sockaddr_un)) return -EINVAL;
    if (address->local.sun_family != AF_UNIX) return -EINVAL;
    uint64_t path_length = length - SOCKET_ADDRESS_FAMILY_SIZE;
    char name[sizeof(address->local.sun_path) + 1];
    memory_copy(name, address->local.sun_path, path_length);
    name[path_length] = '\0';
    if (name[0] == '\0') {
        path[0] = '@';
        memory_copy(path + 1, name + 1, path_length - 1);
        path[path_length] = '\0';
        return 0;
    }
    char resolved[VFS_PATH_MAX];
    int result = vfs_path_join(linux_current_process()->current_directory, name, resolved);
    if (result < 0) return result;
    if (string_length(resolved) >= UNIX_PATH_MAX) return -ENAMETOOLONG;
    string_copy(path, resolved, UNIX_PATH_MAX);
    return 0;
}

static int64_t sys_bind(int64_t fd, uint64_t user_address, uint64_t length) {
    int64_t error = 0;
    open_file_t *file = socket_file(fd, &error);
    if (!file) return error;
    socket_address_t address;
    int result = socket_address_from_user(&address, user_address, length);
    if (result < 0) return result;
    if (file->operations == &inet_operations) {
        if (length < sizeof(struct sockaddr_in)) return -EINVAL;
        if (address.family != AF_INET && (address.family != AF_UNSPEC || address.inet.sin_addr != INADDR_ANY))
            return -EAFNOSUPPORT;
        net_sock_t *socket = file->private_data;
        socket->bind_ip   = address.inet.sin_addr;
        socket->bind_port = byte_swap_16(address.inet.sin_port);
        return 0;
    }
    unix_sock_t *socket = file->private_data;
    if (socket->state != SOCK_ST_UNBOUND || socket->path[0]) return -EINVAL;
    char path[UNIX_PATH_MAX + 1];
    result = unix_address_path(&address, length, path);
    if (result < 0) return result;
    if (unix_sock_find(path)) return -EADDRINUSE;
    string_copy(socket->path, path, UNIX_PATH_MAX);
    return 0;
}

static int64_t sys_listen(int64_t fd, int64_t backlog) {
    (void)backlog;
    int64_t error = 0;
    open_file_t *file = socket_file(fd, &error);
    if (!file) return error;
    if (file->operations == &inet_operations) {
        net_sock_t *socket = file->private_data;
        if (!socket->bind_port) return -EINVAL;
        inet_attach(socket, tcp_listen(socket->bind_port));
        return socket->pcb ? 0 : -ENOMEM;
    }
    unix_sock_t *socket = file->private_data;
    if (!socket->path[0] || (socket->state != SOCK_ST_UNBOUND && socket->state != SOCK_ST_LISTENING)) return -EINVAL;
    socket->state = SOCK_ST_LISTENING;
    return 0;
}

static int64_t inet_connect(open_file_t *file, const socket_address_t *address, uint64_t length) {
    net_sock_t *socket = file->private_data;
    if (socket->pcb && tcp_established(socket->pcb)) return -EISCONN;
    if (length < sizeof(struct sockaddr_in)) return -EINVAL;
    if (address->family != AF_INET) return -EAFNOSUPPORT;
    inet_attach(socket, tcp_connect(address->inet.sin_addr, byte_swap_16(address->inet.sin_port)));
    if (!socket->pcb) return -ECONNREFUSED;
    if (file_nonblocking(file)) return -EINPROGRESS;
    uint64_t deadline = tick_count + CONNECT_TIMEOUT_TICKS;
    while (!tcp_established(socket->pcb)) {
        if (tick_count >= deadline) {
            inet_detach(socket);
            return -ETIMEDOUT;
        }
        if (linux_wait_queue_sleep(&socket->queue, deadline) == WAIT_INTERRUPTED) return -EINTR;
    }
    return 0;
}

static int64_t sys_connect(int64_t fd, uint64_t user_address, uint64_t length) {
    int64_t error = 0;
    open_file_t *file = socket_file(fd, &error);
    if (!file) return error;
    socket_address_t address;
    int result = socket_address_from_user(&address, user_address, length);
    if (result < 0) return result;
    if (file->operations == &inet_operations) return inet_connect(file, &address, length);
    unix_sock_t *client = file->private_data;
    if (client->state == SOCK_ST_CONNECTED) return -EISCONN;
    if (client->state != SOCK_ST_UNBOUND) return -EINVAL;
    char path[UNIX_PATH_MAX + 1];
    result = unix_address_path(&address, length, path);
    if (result < 0) return result;
    unix_sock_t *listener = unix_sock_find(path);
    if (!listener) return -ECONNREFUSED;
    int next = (listener->aq_tail + 1) % UNIX_ACCEPT_Q;
    if (next == listener->aq_head) return -EAGAIN;
    unix_sock_t *server = unix_sock_alloc();
    if (!server) return -ENOMEM;
    server->state = client->state = SOCK_ST_CONNECTED;
    server->peer  = client;
    client->peer  = server;
    string_copy(server->path, path, UNIX_PATH_MAX);
    listener->accept_q[listener->aq_tail] = server;
    listener->aq_tail = next;
    unix_sock_wake(listener, POLLIN);
    return 0;
}

/* Like Linux, a fault writing the peer address drops the new connection and returns -EFAULT. */
static int64_t sys_accept4(int64_t fd, uint64_t user_address, uint64_t user_length_address, uint64_t flags) {
    if (flags & ~(uint64_t)(SOCK_CLOEXEC | SOCK_NONBLOCK)) return -EINVAL;
    int64_t error = 0;
    open_file_t *file = socket_file(fd, &error);
    if (!file) return error;
    open_file_t *accepted;
    if (file->operations == &inet_operations) {
        net_sock_t *listener = file->private_data;
        if (!listener->pcb) return -EINVAL;
        struct tcp_pcb *connection;
        while (!(connection = tcp_accept(listener->pcb))) {
            if (file_nonblocking(file)) return -EAGAIN;
            if (linux_wait_queue_sleep(&listener->queue, 0) == WAIT_INTERRUPTED) return -ERESTARTSYS;
        }
        net_sock_t *socket = net_sock_alloc(SOCK_STREAM);
        if (!socket) { tcp_close(connection); return -ENOMEM; }
        inet_attach(socket, connection);
        accepted = inet_file_create(socket, (uint32_t)flags & O_NONBLOCK);
        if (!accepted) { inet_release(&(open_file_t){ .private_data = socket }); return -ENOMEM; }
    } else {
        unix_sock_t *listener = file->private_data;
        if (listener->state != SOCK_ST_LISTENING) return -EINVAL;
        int result = file_wait_ready(file, POLLIN);
        if (result < 0) return result;
        unix_sock_t *server = listener->accept_q[listener->aq_head];
        listener->aq_head = (listener->aq_head + 1) % UNIX_ACCEPT_Q;
        accepted = unix_file_create(server, (uint32_t)flags & O_NONBLOCK);
        if (!accepted) { unix_release(&(open_file_t){ .private_data = server }); return -ENOMEM; }
    }
    if (user_address) {
        socket_address_t address;
        int length = socket_address_build(accepted, 1, &address);
        int result = length < 0 ? length : socket_address_to_user(&address, length, user_address, user_length_address);
        if (result < 0) { open_file_release(accepted); return result; }
    }
    return install_socket(accepted, flags);
}

static int64_t sys_accept(int64_t fd, uint64_t address, uint64_t length_address) {
    return sys_accept4(fd, address, length_address, 0);
}

/* ── Payload: iovecs and the bounce buffer ───────────────────────────── */

/* Linux import_iovec: one copy of the array, EINVAL for a negative length, EFAULT for a range outside user space. */
static int vector_import(uint64_t user_vectors, uint64_t count, struct iovec *small_vectors, struct iovec **vectors,
                         uint64_t *total) {
    *vectors = small_vectors;
    if (count > SOCKET_SMALL_VECTOR_COUNT) {
        *vectors = kmalloc(count * sizeof(struct iovec));
        if (!*vectors) { *vectors = small_vectors; return -ENOMEM; }
    }
    int result = copy_from_user(*vectors, user_vectors, count * sizeof(struct iovec));
    *total = 0;
    for (uint64_t index = 0; result == 0 && index < count; index++) {
        struct iovec *vector = &(*vectors)[index];
        if ((int64_t)vector->iov_len < 0) { result = -EINVAL; break; }
        if (vector->iov_len && !user_range_valid(vector->iov_base, vector->iov_len)) { result = -EFAULT; break; }
        if (vector->iov_len > MAX_RW_COUNT - *total) vector->iov_len = MAX_RW_COUNT - *total;
        *total += vector->iov_len;
    }
    if (result < 0 && *vectors != small_vectors) { kfree(*vectors); *vectors = small_vectors; }
    return result;
}

typedef struct {
    const struct iovec *vectors;
    uint64_t            count;
    uint64_t            index;    /* current iovec */
    uint64_t            offset;   /* bytes of it already moved */
} vector_cursor_t;

/* Moves up to length bytes between buffer and the user iovecs; stops before the piece that faults. */
static uint64_t vector_copy(vector_cursor_t *cursor, uint8_t *buffer, uint64_t length, int to_user, int *fault) {
    uint64_t done = 0;
    *fault = 0;
    while (done < length && cursor->index < cursor->count) {
        const struct iovec *vector = &cursor->vectors[cursor->index];
        uint64_t piece = vector->iov_len - cursor->offset;
        if (piece > length - done) piece = length - done;
        uint64_t user_address = vector->iov_base + cursor->offset;
        int result = to_user ? copy_to_user(user_address, buffer + done, piece)
                             : copy_from_user(buffer + done, user_address, piece);
        if (result < 0) { *fault = 1; break; }
        done += piece;
        cursor->offset += piece;
        if (cursor->offset == vector->iov_len) { cursor->index++; cursor->offset = 0; }
    }
    return done;
}

/* Runs one socket transfer on a kernel buffer with MSG_DONTWAIT applied to this call only. */
static int64_t socket_transfer(open_file_t *file, void *buffer, uint64_t length, uint64_t flags, int sending) {
    linux_thread_t *thread = linux_current_thread();
    int saved = thread->call_nonblocking;
    thread->call_nonblocking = saved || (flags & MSG_DONTWAIT) != 0;
    int64_t result;
    if (file->operations == &unix_operations)
        result = sending ? unix_send(file, buffer, length, (flags & MSG_NOSIGNAL) != 0)
                         : unix_receive(file, buffer, length, (flags & MSG_PEEK) != 0);
    else
        result = sending ? inet_write(file, buffer, length) : inet_read(file, buffer, length);
    thread->call_nonblocking = saved;
    return result;
}

/* SCM_RIGHTS files collected from one message; each holds a reference until it is queued or dropped. */
typedef struct {
    open_file_t *files[UNIX_PASSED_FILES_MAX];
    uint64_t     count;
} socket_rights_t;

static void rights_release(socket_rights_t *rights) {
    while (rights->count) open_file_release(rights->files[--rights->count]);
}

/* Parses the kernel copy of the control data (Linux __scm_send): -EINVAL for a bad header, -EBADF for a bad fd. */
static int rights_collect(const uint8_t *control, uint64_t length, socket_rights_t *rights) {
    uint64_t offset = 0;
    while (offset + sizeof(struct cmsghdr) <= length) {
        struct cmsghdr header;
        memory_copy(&header, control + offset, sizeof(header));
        if (header.cmsg_len < sizeof(struct cmsghdr) || header.cmsg_len > length - offset) return -EINVAL;
        if (header.cmsg_level == SOL_SOCKET && header.cmsg_type == SCM_RIGHTS) {
            uint64_t count = (header.cmsg_len - sizeof(struct cmsghdr)) / sizeof(int32_t);
            if (count > SCM_MAX_FD) return -EINVAL;
            for (uint64_t index = 0; index < count; index++) {
                int32_t fd;
                memory_copy(&fd, control + offset + sizeof(struct cmsghdr) + index * sizeof(int32_t), sizeof(fd));
                open_file_t *passed = fd_get(linux_current_process()->files, fd);
                if (!passed) return -EBADF;
                if (rights->count == UNIX_PASSED_FILES_MAX) return -ETOOMANYREFS;
                open_file_retain(passed);
                rights->files[rights->count++] = passed;
            }
        }
        offset += CMSG_ALIGN(header.cmsg_len);
    }
    return 0;
}

/* Queues the files on the peer; mappable ones also go to the in-kernel Wayland server queue. */
static int rights_commit(unix_sock_t *socket, socket_rights_t *rights) {
    if (!rights->count) return 0;
    unix_sock_t *peer = socket->peer;
    if (!peer) return -ENOTCONN;
    if (peer->passed_count + rights->count > UNIX_PASSED_FILES_MAX) return -ETOOMANYREFS;
    for (uint64_t index = 0; index < rights->count; index++) {
        open_file_t *passed = rights->files[index];
        peer->passed_files[(peer->passed_head + peer->passed_count) % UNIX_PASSED_FILES_MAX] = passed;
        peer->passed_count++;
        vnode_t *vn = passed->vnode;
        uint64_t size = 0;
        uint64_t physical = (vn && vn->ops && vn->ops->mmap_phys) ? vn->ops->mmap_phys(vn, 0, &size) : 0;
        if (physical) unix_fd_push(peer, phys_to_virt(physical), size);
    }
    rights->count = 0;
    return 0;
}

/* Sends the iovec payload in bounce-buffer chunks; the rights go out once the first chunk was copied in. */
static int64_t socket_send(open_file_t *file, vector_cursor_t *cursor, uint64_t total, uint64_t flags,
                           socket_rights_t *rights) {
    uint64_t bounce_size = total < SOCKET_BOUNCE_SIZE ? total : SOCKET_BOUNCE_SIZE;
    uint8_t *bounce = bounce_size ? kmalloc(bounce_size) : NULL;
    if (bounce_size && !bounce) return -ENOMEM;
    int64_t sent = 0;
    int rights_pending = 1;
    for (;;) {
        int fault;
        uint64_t filled = vector_copy(cursor, bounce, bounce_size, 0, &fault);
        if (fault && !filled) { if (!sent) sent = -EFAULT; break; }
        if (rights_pending && file->operations == &unix_operations) {
            int result = rights_commit(file->private_data, rights);
            if (result < 0) { sent = result; break; }
        }
        rights_pending = 0;
        if (!filled) break;
        int64_t result = socket_transfer(file, bounce, filled, flags, 1);
        if (result < 0) { if (!sent) sent = result; break; }
        sent += result;
        if ((uint64_t)result < filled || fault) break;
    }
    kfree(bounce);
    return sent;
}

/* Receives into the bounce buffer and copies out; AF_UNIX data is peeked first and only consumed once copied. */
static int64_t socket_receive(open_file_t *file, vector_cursor_t *cursor, uint64_t total, uint64_t flags) {
    uint64_t bounce_size = total < SOCKET_BOUNCE_SIZE ? total : SOCKET_BOUNCE_SIZE;
    uint8_t *bounce = bounce_size ? kmalloc(bounce_size) : NULL;
    if (bounce_size && !bounce) return -ENOMEM;
    unix_sock_t *unix_socket = file->operations == &unix_operations ? file->private_data : NULL;
    int consume_after_copy = unix_socket && !(flags & MSG_PEEK);
    int64_t received = 0;
    do {
        uint64_t wanted = total - (uint64_t)received;
        if (wanted > bounce_size) wanted = bounce_size;
        uint64_t call_flags = (received ? flags | MSG_DONTWAIT : flags) | (consume_after_copy ? MSG_PEEK : 0);
        int64_t result = socket_transfer(file, bounce, wanted, call_flags, 0);
        if (result <= 0) { if (!received) received = result; break; }
        int fault;
        uint64_t copied = vector_copy(cursor, bounce, (uint64_t)result, 1, &fault);
        if (consume_after_copy && copied) {
            unix_rx_pop(unix_socket, bounce, (uint32_t)copied);
        }
        received += (int64_t)copied;
        if (fault) { if (!received) received = -EFAULT; break; }
        if ((uint64_t)result < wanted) break;
    } while ((uint64_t)received < total && !(flags & MSG_PEEK));
    kfree(bounce);
    return received;
}

/* ── send / receive syscalls ─────────────────────────────────────────── */

/* Linux rejects a destination address on a stream socket: EISCONN when connected, else EOPNOTSUPP. */
static int stream_destination_check(open_file_t *file, uint64_t name_length) {
    if (!name_length || file->operations != &unix_operations) return 0;
    return ((unix_sock_t *)file->private_data)->state == SOCK_ST_CONNECTED ? -EISCONN : -EOPNOTSUPP;
}

static int64_t sys_sendto(int64_t fd, uint64_t buffer, uint64_t length, uint64_t flags, uint64_t user_address,
                          uint64_t address_length) {
    if (length > MAX_RW_COUNT) length = MAX_RW_COUNT;
    if (length && !user_range_valid(buffer, length)) return -EFAULT;
    int64_t error = 0;
    open_file_t *file = socket_file(fd, &error);
    if (!file) return error;
    uint64_t name_length = 0;
    if (user_address) {
        socket_address_t address;
        int result = socket_address_from_user(&address, user_address, address_length);
        if (result < 0) return result;
        name_length = (uint32_t)address_length;
    }
    int result = stream_destination_check(file, name_length);
    if (result < 0) return result;
    struct iovec vector = { .iov_base = buffer, .iov_len = length };
    vector_cursor_t cursor = { .vectors = &vector, .count = 1 };
    socket_rights_t rights = { .count = 0 };
    return socket_send(file, &cursor, length, flags, &rights);
}

static int64_t sys_recvfrom(int64_t fd, uint64_t buffer, uint64_t length, uint64_t flags, uint64_t user_address,
                            uint64_t user_length_address) {
    if (length > MAX_RW_COUNT) length = MAX_RW_COUNT;
    if (length && !user_range_valid(buffer, length)) return -EFAULT;
    int64_t error = 0;
    open_file_t *file = socket_file(fd, &error);
    if (!file) return error;
    struct iovec vector = { .iov_base = buffer, .iov_len = length };
    vector_cursor_t cursor = { .vectors = &vector, .count = 1 };
    int64_t received = socket_receive(file, &cursor, length, flags);
    if (received >= 0 && user_address) {
        int result = socket_address_to_user(NULL, 0, user_address, user_length_address);   /* streams report no source */
        if (result < 0) return result;
    }
    return received;
}

/* Builds the SCM_RIGHTS message in kernel memory; if it cannot be copied out the new descriptors are closed again. */
static void receive_rights(unix_sock_t *socket, struct msghdr *message, uint64_t flags) {
    uint64_t capacity = message->msg_control ? message->msg_controllen : 0;
    message->msg_controllen = 0;
    if (!socket->passed_count) return;
    if (capacity < sizeof(struct cmsghdr) + sizeof(int32_t)) { message->msg_flags |= MSG_CTRUNC; return; }
    struct {
        struct cmsghdr header;
        int32_t        fds[UNIX_PASSED_FILES_MAX];
    } control;
    uint64_t fit = (capacity - sizeof(struct cmsghdr)) / sizeof(int32_t);
    uint64_t delivered = 0;
    fd_table_t *files = linux_current_process()->files;
    while (socket->passed_count) {
        open_file_t *passed = socket->passed_files[socket->passed_head];
        socket->passed_head = (socket->passed_head + 1) % UNIX_PASSED_FILES_MAX;
        socket->passed_count--;
        if (delivered == fit) { open_file_release(passed); message->msg_flags |= MSG_CTRUNC; continue; }
        int fd = fd_install(files, passed, 0, (flags & MSG_CMSG_CLOEXEC) != 0);
        if (fd < 0) { message->msg_flags |= MSG_CTRUNC; continue; }
        control.fds[delivered++] = fd;
    }
    if (!delivered) return;
    control.header.cmsg_len   = sizeof(struct cmsghdr) + delivered * sizeof(int32_t);
    control.header.cmsg_level = SOL_SOCKET;
    control.header.cmsg_type  = SCM_RIGHTS;
    if (copy_to_user(message->msg_control, &control, control.header.cmsg_len) < 0) {
        for (uint64_t index = 0; index < delivered; index++) fd_close(files, control.fds[index]);
        message->msg_flags |= MSG_CTRUNC;
        return;
    }
    uint64_t used = CMSG_ALIGN(control.header.cmsg_len);
    message->msg_controllen = used < capacity ? used : capacity;
}

/* Linux __copy_msghdr: one copy of the header, then the iovec array once. */
static int message_import(uint64_t message_address, struct msghdr *message, struct iovec *small_vectors,
                          struct iovec **vectors, uint64_t *total) {
    *vectors = small_vectors;
    if (copy_from_user(message, message_address, sizeof(*message)) < 0) return -EFAULT;
    if (!message->msg_name) message->msg_namelen = 0;
    if ((int32_t)message->msg_namelen < 0) return -EINVAL;
    if (message->msg_namelen > SOCKET_ADDRESS_STORAGE_SIZE) message->msg_namelen = SOCKET_ADDRESS_STORAGE_SIZE;
    if (message->msg_iovlen > UIO_MAXIOV) return -EMSGSIZE;
    return vector_import(message->msg_iov, message->msg_iovlen, small_vectors, vectors, total);
}

static int64_t send_message(open_file_t *file, const struct msghdr *message, vector_cursor_t *cursor, uint64_t total,
                            uint64_t flags) {
    if (message->msg_namelen) {
        socket_address_t address;
        if (socket_address_from_user(&address, message->msg_name, message->msg_namelen) < 0) return -EFAULT;
    }
    if (message->msg_controllen > SOCKET_CONTROL_MAXIMUM) return -ENOBUFS;
    uint8_t *control = NULL;
    if (message->msg_controllen) {
        control = kmalloc(message->msg_controllen);
        if (!control) return -ENOBUFS;
        if (copy_from_user(control, message->msg_control, message->msg_controllen) < 0) { kfree(control); return -EFAULT; }
    }
    socket_rights_t rights = { .count = 0 };
    int64_t result = file->operations == &unix_operations ? rights_collect(control, message->msg_controllen, &rights) : 0;
    kfree(control);
    if (result == 0) result = stream_destination_check(file, message->msg_namelen);
    if (result == 0) result = socket_send(file, cursor, total, flags, &rights);
    rights_release(&rights);
    return result;
}

static int64_t receive_message(open_file_t *file, uint64_t message_address, struct msghdr *message,
                               vector_cursor_t *cursor, uint64_t total, uint64_t flags) {
    int64_t received = socket_receive(file, cursor, total, flags);
    if (received < 0) return received;
    message->msg_flags = 0;
    if (file->operations == &unix_operations) receive_rights(file->private_data, message, flags);
    else message->msg_controllen = 0;
    if (message->msg_name && socket_address_store(NULL, 0, message->msg_name, (int32_t)message->msg_namelen,
                                                  message_address + offsetof(struct msghdr, msg_namelen)) < 0)
        return -EFAULT;
    if (put_user(message->msg_flags, message_address + offsetof(struct msghdr, msg_flags)) < 0 ||
        put_user(message->msg_controllen, message_address + offsetof(struct msghdr, msg_controllen)) < 0)
        return -EFAULT;
    return received;
}

static int64_t message_transfer(int64_t fd, uint64_t message_address, uint64_t flags, int sending) {
    int64_t error = 0;
    open_file_t *file = socket_file(fd, &error);
    if (!file) return error;
    struct msghdr message;
    struct iovec small_vectors[SOCKET_SMALL_VECTOR_COUNT];
    struct iovec *vectors;
    uint64_t total;
    int64_t result = message_import(message_address, &message, small_vectors, &vectors, &total);
    if (result < 0) return result;
    vector_cursor_t cursor = { .vectors = vectors, .count = message.msg_iovlen };
    result = sending ? send_message(file, &message, &cursor, total, flags)
                     : receive_message(file, message_address, &message, &cursor, total, flags);
    if (vectors != small_vectors) kfree(vectors);
    return result;
}

static int64_t sys_sendmsg(int64_t fd, uint64_t message, uint64_t flags) { return message_transfer(fd, message, flags, 1); }
static int64_t sys_recvmsg(int64_t fd, uint64_t message, uint64_t flags) { return message_transfer(fd, message, flags, 0); }

static int64_t sys_shutdown(int64_t fd, uint64_t how) {
    int64_t error = 0;
    open_file_t *file = socket_file(fd, &error);
    if (!file) return error;
    if (how > SHUT_RDWR) return -EINVAL;
    if (file->operations == &inet_operations) {
        net_sock_t *socket = file->private_data;
        if (socket->pcb && how != SHUT_RD) inet_detach(socket);
        return 0;
    }
    unix_sock_t *socket = file->private_data;
    if (socket->state != SOCK_ST_CONNECTED && socket->state != SOCK_ST_DISCONNECTED) return -ENOTCONN;
    if (how != SHUT_RD) socket->write_shutdown = 1;
    if (socket->peer) unix_sock_wake(socket->peer, POLLIN | POLLHUP);
    unix_sock_wake(socket, LINUX_WAKE_ALL);
    return 0;
}

static int64_t socket_name_to_user(int64_t fd, uint64_t user_address, uint64_t user_length_address, int peer) {
    int64_t error = 0;
    open_file_t *file = socket_file(fd, &error);
    if (!file) return error;
    socket_address_t address;
    int length = socket_address_build(file, peer, &address);
    if (length < 0) return length;
    return socket_address_to_user(&address, length, user_address, user_length_address);
}

static int64_t sys_getsockname(int64_t fd, uint64_t address, uint64_t length_address) {
    return socket_name_to_user(fd, address, length_address, 0);
}

static int64_t sys_getpeername(int64_t fd, uint64_t address, uint64_t length_address) {
    return socket_name_to_user(fd, address, length_address, 1);
}

static int64_t sys_setsockopt(int64_t fd) {
    int64_t error = 0;
    return socket_file(fd, &error) ? 0 : error;
}

/* Linux sock_getsockopt: a short buffer gets a truncated value, and the copied length is written back. */
static int64_t sys_getsockopt(int64_t fd, uint64_t level, uint64_t option, uint64_t value_address, uint64_t length_address) {
    int64_t error = 0;
    open_file_t *file = socket_file(fd, &error);
    if (!file) return error;
    int32_t length;
    if (get_user(length, length_address) < 0) return -EFAULT;
    if (length < 0) return -EINVAL;
    int32_t value = 0;
    if (level == SOL_SOCKET && option == SO_TYPE) {
        value = SOCK_STREAM;
        if (file->operations == &inet_operations) value = ((net_sock_t *)file->private_data)->sock_type;
    }
    if (length > (int32_t)sizeof(value)) length = sizeof(value);
    if (copy_to_user(value_address, &value, (uint64_t)length) < 0) return -EFAULT;
    return put_user(length, length_address);
}

void linux_register_socket_syscalls(syscall_fn_t *table) {
    SYSCALL(table, 41,  sys_socket);
    SYSCALL(table, 42,  sys_connect);
    SYSCALL(table, 43,  sys_accept);
    SYSCALL(table, 44,  sys_sendto);
    SYSCALL(table, 45,  sys_recvfrom);
    SYSCALL(table, 46,  sys_sendmsg);
    SYSCALL(table, 47,  sys_recvmsg);
    SYSCALL(table, 48,  sys_shutdown);
    SYSCALL(table, 49,  sys_bind);
    SYSCALL(table, 50,  sys_listen);
    SYSCALL(table, 51,  sys_getsockname);
    SYSCALL(table, 52,  sys_getpeername);
    SYSCALL(table, 53,  sys_socketpair);
    SYSCALL(table, 54,  sys_setsockopt);
    SYSCALL(table, 55,  sys_getsockopt);
    SYSCALL(table, 288, sys_accept4);
}
