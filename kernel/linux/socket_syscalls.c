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

static int unix_poll(open_file_t *file) {
    unix_sock_t *socket = file->private_data;
    if (socket->state == SOCK_ST_LISTENING) return socket->aq_head != socket->aq_tail ? POLLIN : 0;
    if (socket->state == SOCK_ST_UNBOUND) return POLLOUT | POLLHUP;
    int ready = 0;
    if (ring_used(socket)) ready |= POLLIN;
    if (unix_peer_finished(socket)) ready |= POLLIN | POLLHUP;
    if (socket->peer && ring_free(socket->peer)) ready |= POLLOUT;
    if (socket->state == SOCK_ST_DISCONNECTED) ready |= POLLERR;
    return ready;
}

/* The in-kernel Wayland server never notifies, so sockets talking to it are re-polled every tick. */
static uint64_t unix_next_event(open_file_t *file) {
    unix_sock_t *socket = file->private_data;
    return (socket->peer && !socket->peer->has_file) ? tick_count + 1 : 0;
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
    if (received && !peek) linux_io_notify();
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
        linux_io_notify();
    }
    return (int64_t)sent;
}

static int64_t unix_read(open_file_t *file, void *buffer, uint64_t count)         { return unix_receive(file, buffer, count, 0); }
static int64_t unix_write(open_file_t *file, const void *buffer, uint64_t count)  { return unix_send(file, buffer, count, 0); }

static int64_t unix_ioctl(open_file_t *file, uint64_t request, uint64_t argument) {
    if (request != FIONREAD) return -ENOTTY;
    if (!user_range_valid(argument, sizeof(int32_t))) return -EFAULT;
    *(int32_t *)argument = (int32_t)ring_used(file->private_data);
    return 0;
}

static void unix_release(open_file_t *file) {
    unix_sock_t *socket = file->private_data;
    if (socket->peer) {
        socket->peer->state = SOCK_ST_DISCONNECTED;
        socket->peer->peer  = NULL;
    }
    if (socket->state == SOCK_ST_LISTENING) {
        while (socket->aq_head != socket->aq_tail) {
            unix_sock_t *pending = socket->accept_q[socket->aq_head];
            socket->aq_head = (socket->aq_head + 1) % UNIX_ACCEPT_Q;
            if (pending->peer) { pending->peer->state = SOCK_ST_DISCONNECTED; pending->peer->peer = NULL; }
            unix_sock_free(pending);
        }
    }
    unix_sock_free(socket);
    linux_io_notify();
}

static const file_operations_t unix_operations = {
    .read = unix_read, .write = unix_write, .poll = unix_poll, .next_event_tick = unix_next_event,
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

static int inet_poll(open_file_t *file) {
    net_sock_t *socket = file->private_data;
    if (!socket->pcb) return POLLOUT;
    int ready = 0;
    if (tcp_rx_available(socket->pcb) > 0) ready |= POLLIN;
    if (tcp_established(socket->pcb)) ready |= POLLOUT;
    return ready;
}

/* The network stack has no wakeups yet, so blocked readers re-check every tick. */
static uint64_t inet_next_event(open_file_t *file) { (void)file; return tick_count + 1; }

static int64_t inet_read(open_file_t *file, void *buffer, uint64_t count) {
    net_sock_t *socket = file->private_data;
    if (!socket->pcb) return -ENOTCONN;
    net_tick();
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

static void inet_release(open_file_t *file) {
    net_sock_t *socket = file->private_data;
    if (socket->pcb) tcp_close(socket->pcb);
    net_sock_free(socket);
}

static const file_operations_t inet_operations = {
    .read = inet_read, .write = inet_write, .poll = inet_poll, .next_event_tick = inet_next_event,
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
    if (!user_range_valid(pair_address, 2 * sizeof(int32_t))) return -EFAULT;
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
    int first_fd = install_socket(first_file, type);
    if (first_fd < 0) { open_file_release(second_file); return first_fd; }
    int second_fd = install_socket(second_file, type);
    if (second_fd < 0) { fd_close(linux_current_process()->files, first_fd); return second_fd; }
    ((int32_t *)pair_address)[0] = first_fd;
    ((int32_t *)pair_address)[1] = second_fd;
    return 0;
}

/* Socket path in the kernel namespace: absolute file path, or "@name" for the abstract namespace. */
static int unix_address_path(uint64_t address, uint64_t length, char *path) {
    if (length <= SOCKET_ADDRESS_FAMILY_SIZE || length > sizeof(struct sockaddr_un)) return -EINVAL;
    if (!user_range_valid(address, length)) return -EFAULT;
    const struct sockaddr_un *unix_address = (const struct sockaddr_un *)address;
    if (unix_address->sun_family != AF_UNIX) return -EINVAL;
    uint64_t path_length = length - SOCKET_ADDRESS_FAMILY_SIZE;
    char name[sizeof(unix_address->sun_path) + 1];
    memory_copy(name, unix_address->sun_path, path_length);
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

/* bind() on a filesystem path creates a socket file there, like Linux; an existing file means EADDRINUSE. */
static int unix_create_socket_file(unix_sock_t *socket, const char *path) {
    vnode_t *node = NULL;
    uint32_t permissions = 0777 & ~linux_current_process()->umask;
    int result = vfs_create(path, VFS_TYPE_SOCK | permissions, &node);
    if (result == VFS_ERROR_EXISTS) return -EADDRINUSE;
    if (result == VFS_ERROR_NOT_SUPPORTED) return -EPERM;
    if (result < 0) return result;
    vfs_retain(node);
    node->uid = linux_current_process()->uid;
    node->gid = linux_current_process()->gid;
    socket->bound_vnode = node;
    return 0;
}

/* connect() target: the listener bound to the socket file at path, or a listener without a file. */
static int unix_find_listener(const char *path, unix_sock_t **listener) {
    vnode_t *node = NULL;
    int result = path[0] == '@' ? VFS_ERROR_NOT_FOUND : vfs_lookup(path, &node);
    if (result == 0) {
        *listener = node->type == VFS_TYPE_SOCK ? unix_sock_find_bound(node) : NULL;
        return *listener ? 0 : -ECONNREFUSED;
    }
    *listener = unix_sock_find(path);
    if (*listener) return 0;
    return path[0] == '@' ? -ECONNREFUSED : result;
}

static uint16_t inet_port(const struct sockaddr_in *address) { return (uint16_t)((address->sin_port >> 8) | (address->sin_port << 8)); }

static int64_t sys_bind(int64_t fd, uint64_t address, uint64_t length) {
    int64_t error = 0;
    open_file_t *file = socket_file(fd, &error);
    if (!file) return error;
    if (file->operations == &inet_operations) {
        if (length < sizeof(struct sockaddr_in) || !user_range_valid(address, sizeof(struct sockaddr_in))) return -EINVAL;
        const struct sockaddr_in *inet_address = (const struct sockaddr_in *)address;
        if (inet_address->sin_family != AF_INET) return -EINVAL;
        net_sock_t *socket = file->private_data;
        socket->bind_ip   = inet_address->sin_addr;
        socket->bind_port = inet_port(inet_address);
        return 0;
    }
    unix_sock_t *socket = file->private_data;
    if (socket->state != SOCK_ST_UNBOUND || socket->path[0]) return -EINVAL;
    char path[UNIX_PATH_MAX + 1];
    int result = unix_address_path(address, length, path);
    if (result < 0) return result;
    if (path[0] == '@') {
        if (unix_sock_find(path)) return -EADDRINUSE;
    } else {
        result = unix_create_socket_file(socket, path);
        if (result < 0) return result;
    }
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
        socket->pcb = tcp_listen(socket->bind_port);
        return socket->pcb ? 0 : -ENOMEM;
    }
    unix_sock_t *socket = file->private_data;
    if (!socket->path[0] || (socket->state != SOCK_ST_UNBOUND && socket->state != SOCK_ST_LISTENING)) return -EINVAL;
    socket->state = SOCK_ST_LISTENING;
    return 0;
}

static int64_t inet_connect(open_file_t *file, uint64_t address, uint64_t length) {
    net_sock_t *socket = file->private_data;
    if (socket->pcb && tcp_established(socket->pcb)) return -EISCONN;
    if (length < sizeof(struct sockaddr_in) || !user_range_valid(address, sizeof(struct sockaddr_in))) return -EINVAL;
    const struct sockaddr_in *inet_address = (const struct sockaddr_in *)address;
    if (inet_address->sin_family != AF_INET) return -EAFNOSUPPORT;
    socket->pcb = tcp_connect(inet_address->sin_addr, inet_port(inet_address));
    if (!socket->pcb) return -ECONNREFUSED;
    if (file->status_flags & O_NONBLOCK) return -EINPROGRESS;
    uint64_t deadline = tick_count + CONNECT_TIMEOUT_TICKS;
    while (!tcp_established(socket->pcb)) {
        if (tick_count >= deadline) {
            tcp_close(socket->pcb);
            socket->pcb = NULL;
            return -ETIMEDOUT;
        }
        net_tick();
        if (linux_io_wait(tick_count + 1) == WAIT_INTERRUPTED) return -EINTR;
    }
    return 0;
}

static int64_t sys_connect(int64_t fd, uint64_t address, uint64_t length) {
    int64_t error = 0;
    open_file_t *file = socket_file(fd, &error);
    if (!file) return error;
    if (file->operations == &inet_operations) return inet_connect(file, address, length);
    unix_sock_t *client = file->private_data;
    if (client->state == SOCK_ST_CONNECTED) return -EISCONN;
    if (client->state != SOCK_ST_UNBOUND) return -EINVAL;
    char path[UNIX_PATH_MAX + 1];
    int result = unix_address_path(address, length, path);
    if (result < 0) return result;
    unix_sock_t *listener = NULL;
    result = unix_find_listener(path, &listener);
    if (result < 0) return result;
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
    linux_io_notify();
    return 0;
}

static int64_t sys_accept4(int64_t fd, uint64_t address, uint64_t length_address, uint64_t flags) {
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
            if (file->status_flags & O_NONBLOCK) return -EAGAIN;
            net_tick();
            if (linux_io_wait(tick_count + 1) == WAIT_INTERRUPTED) return -ERESTARTSYS;
        }
        net_sock_t *socket = net_sock_alloc(SOCK_STREAM);
        if (!socket) { tcp_close(connection); return -ENOMEM; }
        socket->pcb = connection;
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
    if (address && length_address && user_range_valid(length_address, sizeof(uint32_t))) {
        uint32_t capacity = *(uint32_t *)length_address;
        if (capacity >= SOCKET_ADDRESS_FAMILY_SIZE && user_range_valid(address, SOCKET_ADDRESS_FAMILY_SIZE)) {
            *(uint16_t *)address = file->operations == &inet_operations ? AF_INET : AF_UNIX;
            *(uint32_t *)length_address = SOCKET_ADDRESS_FAMILY_SIZE;
        }
    }
    return install_socket(accepted, flags);
}

static int64_t sys_accept(int64_t fd, uint64_t address, uint64_t length_address) {
    return sys_accept4(fd, address, length_address, 0);
}

/* Runs one socket transfer with MSG_DONTWAIT applied to this call only. */
static int64_t socket_transfer(open_file_t *file, void *buffer, uint64_t length, uint64_t flags, int sending) {
    uint32_t saved = file->status_flags;
    if (flags & MSG_DONTWAIT) file->status_flags |= O_NONBLOCK;
    int64_t result;
    if (file->operations == &unix_operations)
        result = sending ? unix_send(file, buffer, length, (flags & MSG_NOSIGNAL) != 0)
                         : unix_receive(file, buffer, length, (flags & MSG_PEEK) != 0);
    else
        result = sending ? inet_write(file, buffer, length) : inet_read(file, buffer, length);
    file->status_flags = saved;
    return result;
}

static int64_t sys_sendto(int64_t fd, uint64_t buffer, uint64_t length, uint64_t flags) {
    int64_t error = 0;
    open_file_t *file = socket_file(fd, &error);
    if (!file) return error;
    if (length && !user_range_valid(buffer, length)) return -EFAULT;
    return socket_transfer(file, (void *)buffer, length, flags, 1);
}

static int64_t sys_recvfrom(int64_t fd, uint64_t buffer, uint64_t length, uint64_t flags, uint64_t address,
                            uint64_t length_address) {
    int64_t error = 0;
    open_file_t *file = socket_file(fd, &error);
    if (!file) return error;
    if (length && !user_range_valid(buffer, length)) return -EFAULT;
    if (address && length_address && user_range_valid(length_address, sizeof(uint32_t))) *(uint32_t *)length_address = 0;
    return socket_transfer(file, (void *)buffer, length, flags, 0);
}

/* SCM_RIGHTS: the files travel to the peer; mappable ones also go to the in-kernel Wayland server queue. */
static int64_t send_rights(unix_sock_t *socket, const struct msghdr *message) {
    if (!message->msg_control || message->msg_controllen < sizeof(struct cmsghdr)) return 0;
    if (!user_range_valid(message->msg_control, message->msg_controllen)) return -EFAULT;
    uint64_t offset = 0;
    while (offset + sizeof(struct cmsghdr) <= message->msg_controllen) {
        const struct cmsghdr *header = (const struct cmsghdr *)(message->msg_control + offset);
        if (header->cmsg_len < sizeof(struct cmsghdr) || offset + header->cmsg_len > message->msg_controllen) return -EINVAL;
        if (header->cmsg_level == SOL_SOCKET && header->cmsg_type == SCM_RIGHTS) {
            if (!socket->peer) return -ENOTCONN;
            const int32_t *fds = (const int32_t *)(header + 1);
            uint64_t count = (header->cmsg_len - sizeof(struct cmsghdr)) / sizeof(int32_t);
            for (uint64_t index = 0; index < count; index++) {
                open_file_t *passed = fd_get(linux_current_process()->files, fds[index]);
                if (!passed) return -EBADF;
                unix_sock_t *peer = socket->peer;
                if (peer->passed_count == UNIX_PASSED_FILES_MAX) return -ETOOMANYREFS;
                open_file_retain(passed);
                peer->passed_files[(peer->passed_head + peer->passed_count) % UNIX_PASSED_FILES_MAX] = passed;
                peer->passed_count++;
                vnode_t *vn = passed->vnode;
                uint64_t size = 0;
                uint64_t physical = (vn && vn->ops && vn->ops->mmap_phys) ? vn->ops->mmap_phys(vn, 0, &size) : 0;
                if (physical) unix_fd_push(peer, phys_to_virt(physical), size);
            }
        }
        offset += CMSG_ALIGN(header->cmsg_len);
    }
    return 0;
}

static int64_t receive_rights(unix_sock_t *socket, struct msghdr *message, uint64_t flags) {
    uint64_t capacity = message->msg_control ? message->msg_controllen : 0;
    message->msg_controllen = 0;
    if (!socket->passed_count) return 0;
    if (capacity < sizeof(struct cmsghdr) + sizeof(int32_t)) { message->msg_flags |= MSG_CTRUNC; return 0; }
    if (!user_range_valid(message->msg_control, capacity)) return -EFAULT;
    struct cmsghdr *header = (struct cmsghdr *)message->msg_control;
    int32_t *fds = (int32_t *)(header + 1);
    uint64_t fit = (capacity - sizeof(struct cmsghdr)) / sizeof(int32_t);
    uint64_t delivered = 0;
    while (socket->passed_count) {
        open_file_t *passed = socket->passed_files[socket->passed_head];
        socket->passed_head = (socket->passed_head + 1) % UNIX_PASSED_FILES_MAX;
        socket->passed_count--;
        if (delivered == fit) { open_file_release(passed); message->msg_flags |= MSG_CTRUNC; continue; }
        int fd = fd_install(linux_current_process()->files, passed, 0, (flags & MSG_CMSG_CLOEXEC) != 0);
        if (fd < 0) { message->msg_flags |= MSG_CTRUNC; continue; }
        fds[delivered++] = fd;
    }
    header->cmsg_len   = sizeof(struct cmsghdr) + delivered * sizeof(int32_t);
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type  = SCM_RIGHTS;
    message->msg_controllen = CMSG_ALIGN(header->cmsg_len);
    return 0;
}

static int64_t message_transfer(int64_t fd, uint64_t message_address, uint64_t flags, int sending) {
    int64_t error = 0;
    open_file_t *file = socket_file(fd, &error);
    if (!file) return error;
    if (!user_range_valid(message_address, sizeof(struct msghdr))) return -EFAULT;
    struct msghdr *message = (struct msghdr *)message_address;
    if (message->msg_iovlen && !user_range_valid(message->msg_iov, message->msg_iovlen * sizeof(struct iovec))) return -EFAULT;
    unix_sock_t *unix_socket = file->operations == &unix_operations ? file->private_data : NULL;
    if (sending && unix_socket) {
        int64_t result = send_rights(unix_socket, message);
        if (result < 0) return result;
    }
    const struct iovec *vector = (const struct iovec *)message->msg_iov;
    int64_t total = 0;
    for (uint64_t index = 0; index < message->msg_iovlen; index++) {
        if (!vector[index].iov_len) continue;
        if (!user_range_valid(vector[index].iov_base, vector[index].iov_len)) return total ? total : -EFAULT;
        int64_t result = socket_transfer(file, (void *)vector[index].iov_base, vector[index].iov_len,
                                         total ? flags | MSG_DONTWAIT : flags, sending);
        if (result < 0) { if (!total) return result; break; }
        total += result;
        if ((uint64_t)result < vector[index].iov_len) break;
    }
    if (!sending) {
        message->msg_flags   = 0;
        message->msg_namelen = 0;
        if (unix_socket) {
            int64_t result = receive_rights(unix_socket, message, flags);
            if (result < 0) return result;
        } else {
            message->msg_controllen = 0;
        }
    }
    return total;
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
        if (socket->pcb && how != SHUT_RD) { tcp_close(socket->pcb); socket->pcb = NULL; }
        return 0;
    }
    unix_sock_t *socket = file->private_data;
    if (socket->state != SOCK_ST_CONNECTED && socket->state != SOCK_ST_DISCONNECTED) return -ENOTCONN;
    if (how != SHUT_RD) socket->write_shutdown = 1;
    linux_io_notify();
    return 0;
}

static int64_t write_socket_address(open_file_t *file, uint64_t address, uint64_t length_address, int peer) {
    if (!user_range_valid(length_address, sizeof(uint32_t))) return -EFAULT;
    uint32_t capacity = *(uint32_t *)length_address;
    if (!user_range_valid(address, capacity)) return capacity ? -EFAULT : 0;
    if (file->operations == &inet_operations) {
        net_sock_t *socket = file->private_data;
        struct sockaddr_in inet_address = { .sin_family = AF_INET, .sin_addr = socket->bind_ip };
        inet_address.sin_port = (uint16_t)((socket->bind_port >> 8) | (socket->bind_port << 8));
        memory_copy((void *)address, &inet_address, capacity < sizeof(inet_address) ? capacity : sizeof(inet_address));
        *(uint32_t *)length_address = sizeof(inet_address);
        return 0;
    }
    unix_sock_t *socket = file->private_data;
    if (peer && !socket->peer) return -ENOTCONN;
    const char *path = peer ? socket->peer->path : socket->path;
    struct sockaddr_un unix_address = { .sun_family = AF_UNIX };
    string_copy(unix_address.sun_path, path, sizeof(unix_address.sun_path));
    uint32_t used = (uint32_t)(SOCKET_ADDRESS_FAMILY_SIZE + (path[0] ? string_length(path) + 1 : 0));
    memory_copy((void *)address, &unix_address, capacity < used ? capacity : used);
    *(uint32_t *)length_address = used;
    return 0;
}

static int64_t sys_getsockname(int64_t fd, uint64_t address, uint64_t length_address) {
    int64_t error = 0;
    open_file_t *file = socket_file(fd, &error);
    return file ? write_socket_address(file, address, length_address, 0) : error;
}

static int64_t sys_getpeername(int64_t fd, uint64_t address, uint64_t length_address) {
    int64_t error = 0;
    open_file_t *file = socket_file(fd, &error);
    return file ? write_socket_address(file, address, length_address, 1) : error;
}

static int64_t sys_setsockopt(int64_t fd) {
    int64_t error = 0;
    return socket_file(fd, &error) ? 0 : error;
}

static int64_t sys_getsockopt(int64_t fd, uint64_t level, uint64_t option, uint64_t value_address, uint64_t length_address) {
    int64_t error = 0;
    open_file_t *file = socket_file(fd, &error);
    if (!file) return error;
    if (!user_range_valid(length_address, sizeof(uint32_t))) return -EFAULT;
    if (*(uint32_t *)length_address < sizeof(int32_t) || !user_range_valid(value_address, sizeof(int32_t))) return -EINVAL;
    int32_t value = 0;
    if (level == SOL_SOCKET && option == SO_TYPE) {
        value = SOCK_STREAM;
        if (file->operations == &inet_operations) value = ((net_sock_t *)file->private_data)->sock_type;
    }
    *(int32_t *)value_address = value;
    *(uint32_t *)length_address = sizeof(int32_t);
    return 0;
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
