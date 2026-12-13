#include "task.h"
#include "unix_socket.h"
#include "../../kernel/mm/heap.h"
#include "../../kernel/mm/vmm.h"
#include "socket.h"
#include "network_interface.h"
#include "platform/system_timer.h"
#include <stddef.h>

#define SOCKET_ADDRESS_FAMILY_SIZE sizeof(uint16_t)
#define IOV_MAXIMUM                1024   /* UIO_MAXIOV */
#define IOV_ON_STACK               8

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

/* ── Socket families: shared helpers ─────────────────────────────────── */

static int is_family_socket(const open_file_t *file) { return file->operations->read == socket_file_read; }
static const socket_family_operations_t *family_of(open_file_t *file) { return ((socket_common_t *)file->private_data)->family; }

/* Looped-back frames reach their receivers before the syscall returns, as Linux's softirq does. */
static int64_t deliver_looped_back_frames(int64_t result) {
    network_interface_process_deferred();
    return result;
}

open_file_t *socket_file_create(const file_operations_t *operations, socket_common_t *socket, uint32_t status_flags) {
    open_file_t *file = open_file_create(operations, O_RDWR | status_flags, VFS_TYPE_SOCK);
    if (file) file->private_data = socket;
    return file;
}

uint64_t socket_message_length(const socket_message_t *message) {
    uint64_t total = 0;
    for (uint64_t index = 0; index < message->vector_count; index++) total += message->vectors[index].iov_len;
    return total;
}

/* Walks the iovecs from byte offset; to_user selects the copy direction. */
static uint64_t socket_message_copy(const socket_message_t *message, uint64_t offset, uint8_t *kernel_memory, uint64_t length,
                                    int to_user) {
    uint64_t done = 0;
    for (uint64_t index = 0; index < message->vector_count && done < length; index++) {
        const struct iovec *vector = &message->vectors[index];
        if (offset >= vector->iov_len) { offset -= vector->iov_len; continue; }
        uint64_t piece = vector->iov_len - offset;
        if (piece > length - done) piece = length - done;
        uint8_t *user = (uint8_t *)(vector->iov_base + offset);
        if (to_user) memory_copy(user, kernel_memory + done, piece);
        else memory_copy(kernel_memory + done, user, piece);
        done += piece;
        offset = 0;
    }
    return done;
}

uint64_t socket_message_gather(const socket_message_t *message, uint64_t offset, void *destination, uint64_t length) {
    return socket_message_copy(message, offset, destination, length, 0);
}

uint64_t socket_message_scatter(socket_message_t *message, uint64_t offset, const void *source, uint64_t length) {
    return socket_message_copy(message, offset, (uint8_t *)source, length, 1);
}

void socket_message_put_control(socket_message_t *message, int level, int type, const void *data, uint32_t length) {
    uint64_t needed = sizeof(struct cmsghdr) + length;
    if (!message->control || message->control_capacity < message->control_length + needed) { message->flags |= MSG_CTRUNC; return; }
    struct cmsghdr header = { .cmsg_len = needed, .cmsg_level = level, .cmsg_type = type };
    uint8_t *destination = (uint8_t *)(message->control + message->control_length);
    memory_copy(destination, &header, sizeof(header));
    memory_copy(destination + sizeof(header), data, length);
    uint64_t aligned = CMSG_ALIGN(needed);
    message->control_length += aligned < message->control_capacity - message->control_length ? aligned
                                                                                               : message->control_capacity - message->control_length;
}

int64_t socket_wait(open_file_t *file, int (*ready)(open_file_t *file), int flags, int sending) {
    socket_common_t *socket = file->private_data;
    uint64_t timeout = sending ? socket->send_timeout_ticks : socket->receive_timeout_ticks;
    uint64_t deadline = timeout ? tick_count + timeout : 0;
    for (;;) {
        if (ready(file)) return 0;
        if ((file->status_flags & O_NONBLOCK) || (flags & MSG_DONTWAIT)) return -EAGAIN;
        if (deadline && tick_count >= deadline) return -EAGAIN;
        // Linux restarts only waits without a timeout (sock_intr_errno).
        if (linux_io_wait(deadline) == WAIT_INTERRUPTED) return timeout ? -EINTR : -ERESTARTSYS;
    }
}

int64_t socket_file_read(open_file_t *file, void *buffer, uint64_t count) {
    struct iovec vector = { (uint64_t)buffer, count };
    socket_message_t message = { .vectors = &vector, .vector_count = 1 };
    return family_of(file)->receive(file, &message, 0);
}

int64_t socket_file_write(open_file_t *file, const void *buffer, uint64_t count) {
    struct iovec vector = { (uint64_t)buffer, count };
    socket_message_t message = { .vectors = &vector, .vector_count = 1 };
    return deliver_looped_back_frames(family_of(file)->send(file, &message, 0));
}

/* ── Syscalls ────────────────────────────────────────────────────────── */

static open_file_t *socket_file(int64_t fd, int64_t *error) {
    open_file_t *file = fd_get(linux_current_process()->files, (int)fd);
    if (!file) { *error = -EBADF; return NULL; }
    if (file->operations != &unix_operations && !is_family_socket(file)) { *error = -ENOTSOCK; return NULL; }
    return file;
}

static int install_socket(open_file_t *file, uint64_t type) {
    return fd_install(linux_current_process()->files, file, 0, (type & SOCK_CLOEXEC) != 0);
}

static int64_t copy_address_in(uint64_t address, uint64_t length, uint8_t *buffer) {
    if (length > SOCKET_ADDRESS_MAXIMUM) return -EINVAL;
    if (length && !user_range_valid(address, length)) return -EFAULT;
    memory_copy(buffer, (const void *)address, length);
    return 0;
}

/* move_addr_to_user: copies at most the caller's capacity and reports the real length. */
static int64_t copy_address_out(uint64_t address, uint64_t length_address, const uint8_t *buffer, uint32_t length) {
    if (!address || !length_address) return 0;
    if (!user_range_valid(length_address, sizeof(int32_t))) return -EFAULT;
    int32_t capacity = *(int32_t *)length_address;
    if (capacity < 0) return -EINVAL;
    uint32_t copied = (uint32_t)capacity < length ? (uint32_t)capacity : length;
    if (copied && !user_range_valid(address, copied)) return -EFAULT;
    memory_copy((void *)address, buffer, copied);
    *(int32_t *)length_address = (int32_t)length;
    return 0;
}

static int64_t sys_socket(uint64_t domain, uint64_t type, uint64_t protocol) {
    if (type & ~(uint64_t)(SOCK_TYPE_MASK | SOCK_NONBLOCK | SOCK_CLOEXEC)) return -EINVAL;
    int kind = (int)(type & SOCK_TYPE_MASK);
    uint32_t status = (uint32_t)type & O_NONBLOCK;
    open_file_t *file = NULL;
    int result;
    switch (domain) {
    case AF_UNIX: {
        if (kind != SOCK_STREAM) return -EPROTONOSUPPORT;
        unix_sock_t *socket = unix_sock_alloc();
        if (!socket) return -ENOMEM;
        file = unix_file_create(socket, status);
        if (!file) { unix_sock_free(socket); return -ENOMEM; }
        return install_socket(file, type);
    }
    case AF_INET:    result = inet_socket_create(kind, (int)protocol, status, &file); break;
    default:         return -EAFNOSUPPORT;
    }
    if (result < 0) return result;
    return install_socket(file, type);
}

static int64_t sys_socketpair(uint64_t domain, uint64_t type, uint64_t protocol, uint64_t pair_address) {
    (void)protocol;
    if (domain != AF_UNIX) return domain == AF_INET ? -EOPNOTSUPP : -EAFNOSUPPORT;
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

static int64_t sys_bind(int64_t fd, uint64_t address, uint64_t length) {
    int64_t error = 0;
    open_file_t *file = socket_file(fd, &error);
    if (!file) return error;
    if (is_family_socket(file)) {
        uint8_t buffer[SOCKET_ADDRESS_MAXIMUM];
        int64_t result = copy_address_in(address, length, buffer);
        if (result < 0) return result;
        return family_of(file)->bind ? family_of(file)->bind(file, buffer, (uint32_t)length) : -EOPNOTSUPP;
    }
    unix_sock_t *socket = file->private_data;
    if (socket->state != SOCK_ST_UNBOUND || socket->path[0]) return -EINVAL;
    char path[UNIX_PATH_MAX + 1];
    int result = unix_address_path(address, length, path);
    if (result < 0) return result;
    if (unix_sock_find(path)) return -EADDRINUSE;
    string_copy(socket->path, path, UNIX_PATH_MAX);
    return 0;
}

static int64_t sys_listen(int64_t fd, int64_t backlog) {
    int64_t error = 0;
    open_file_t *file = socket_file(fd, &error);
    if (!file) return error;
    if (is_family_socket(file)) return family_of(file)->listen ? family_of(file)->listen(file, (int)backlog) : -EOPNOTSUPP;
    unix_sock_t *socket = file->private_data;
    if (!socket->path[0] || (socket->state != SOCK_ST_UNBOUND && socket->state != SOCK_ST_LISTENING)) return -EINVAL;
    socket->state = SOCK_ST_LISTENING;
    return 0;
}

static int64_t sys_connect(int64_t fd, uint64_t address, uint64_t length) {
    int64_t error = 0;
    open_file_t *file = socket_file(fd, &error);
    if (!file) return error;
    if (is_family_socket(file)) {
        uint8_t buffer[SOCKET_ADDRESS_MAXIMUM];
        int64_t result = copy_address_in(address, length, buffer);
        if (result < 0) return result;
        if (!family_of(file)->connect) return -EOPNOTSUPP;
        return deliver_looped_back_frames(family_of(file)->connect(file, buffer, (uint32_t)length));
    }
    unix_sock_t *client = file->private_data;
    if (client->state == SOCK_ST_CONNECTED) return -EISCONN;
    if (client->state != SOCK_ST_UNBOUND) return -EINVAL;
    char path[UNIX_PATH_MAX + 1];
    int result = unix_address_path(address, length, path);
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
    linux_io_notify();
    return 0;
}

static int64_t sys_accept4(int64_t fd, uint64_t address, uint64_t length_address, uint64_t flags) {
    if (flags & ~(uint64_t)(SOCK_CLOEXEC | SOCK_NONBLOCK)) return -EINVAL;
    int64_t error = 0;
    open_file_t *file = socket_file(fd, &error);
    if (!file) return error;
    open_file_t *accepted;
    uint8_t peer_address[SOCKET_ADDRESS_MAXIMUM];
    uint32_t peer_length = SOCKET_ADDRESS_FAMILY_SIZE;
    if (is_family_socket(file)) {
        if (!family_of(file)->accept) return -EOPNOTSUPP;
        int64_t result = family_of(file)->accept(file, (uint32_t)flags & O_NONBLOCK, &accepted, peer_address, &peer_length);
        if (result < 0) return result;
    } else {
        unix_sock_t *listener = file->private_data;
        if (listener->state != SOCK_ST_LISTENING) return -EINVAL;
        int result = file_wait_ready(file, POLLIN);
        if (result < 0) return result;
        unix_sock_t *server = listener->accept_q[listener->aq_head];
        listener->aq_head = (listener->aq_head + 1) % UNIX_ACCEPT_Q;
        accepted = unix_file_create(server, (uint32_t)flags & O_NONBLOCK);
        if (!accepted) { unix_release(&(open_file_t){ .private_data = server }); return -ENOMEM; }
        uint16_t family = AF_UNIX;
        memory_copy(peer_address, &family, sizeof(family));
    }
    int64_t result = copy_address_out(address, length_address, peer_address, peer_length);
    if (result < 0) { open_file_release(accepted); return result; }
    return install_socket(accepted, flags);
}

static int64_t sys_accept(int64_t fd, uint64_t address, uint64_t length_address) {
    return sys_accept4(fd, address, length_address, 0);
}

/* Runs one Unix socket transfer with MSG_DONTWAIT applied to this call only. */
static int64_t unix_transfer(open_file_t *file, void *buffer, uint64_t length, uint64_t flags, int sending) {
    uint32_t saved = file->status_flags;
    if (flags & MSG_DONTWAIT) file->status_flags |= O_NONBLOCK;
    int64_t result = sending ? unix_send(file, buffer, length, (flags & MSG_NOSIGNAL) != 0)
                             : unix_receive(file, buffer, length, (flags & MSG_PEEK) != 0);
    file->status_flags = saved;
    return result;
}

static int64_t sys_sendto(int64_t fd, uint64_t buffer, uint64_t length, uint64_t flags, uint64_t address, uint64_t address_length) {
    int64_t error = 0;
    open_file_t *file = socket_file(fd, &error);
    if (!file) return error;
    if (length && !user_range_valid(buffer, length)) return -EFAULT;
    if (!is_family_socket(file)) return unix_transfer(file, (void *)buffer, length, flags, 1);
    struct iovec vector = { buffer, length };
    socket_message_t message = { .vectors = &vector, .vector_count = 1 };
    if (address) {
        int64_t result = copy_address_in(address, address_length, message.address);
        if (result < 0) return result;
        message.address_length = (uint32_t)address_length;
    }
    return deliver_looped_back_frames(family_of(file)->send(file, &message, (int)flags));
}

static int64_t sys_recvfrom(int64_t fd, uint64_t buffer, uint64_t length, uint64_t flags, uint64_t address,
                            uint64_t length_address) {
    int64_t error = 0;
    open_file_t *file = socket_file(fd, &error);
    if (!file) return error;
    if (length && !user_range_valid(buffer, length)) return -EFAULT;
    if (!is_family_socket(file)) {
        if (address && length_address && user_range_valid(length_address, sizeof(uint32_t))) *(uint32_t *)length_address = 0;
        return unix_transfer(file, (void *)buffer, length, flags, 0);
    }
    struct iovec vector = { buffer, length };
    socket_message_t message = { .vectors = &vector, .vector_count = 1 };
    int64_t received = family_of(file)->receive(file, &message, (int)flags);
    if (received < 0) return received;
    int64_t result = copy_address_out(address, length_address, message.address, message.address_length);
    return result < 0 ? result : received;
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

/* sendmsg/recvmsg on a Unix socket: the iovecs go through the stream one by one (SCM_RIGHTS travels alongside). */
static int64_t unix_message_transfer(open_file_t *file, struct msghdr *message, const struct iovec *vector, uint64_t flags, int sending) {
    unix_sock_t *socket = file->private_data;
    if (sending) {
        int64_t result = send_rights(socket, message);
        if (result < 0) return result;
    }
    int64_t total = 0;
    for (uint64_t index = 0; index < message->msg_iovlen; index++) {
        if (!vector[index].iov_len) continue;
        int64_t result = unix_transfer(file, (void *)vector[index].iov_base, vector[index].iov_len, total ? flags | MSG_DONTWAIT : flags,
                                       sending);
        if (result < 0) { if (!total) return result; break; }
        total += result;
        if ((uint64_t)result < vector[index].iov_len) break;
    }
    if (!sending) {
        message->msg_flags = 0;
        message->msg_namelen = 0;
        int64_t result = receive_rights(socket, message, flags);
        if (result < 0) return result;
    }
    return total;
}

/* One sendmsg or recvmsg: the msghdr and the iovec array are copied in, the results written back. */
static int64_t message_transfer(open_file_t *file, uint64_t message_address, uint64_t flags, int sending) {
    if (!user_range_valid(message_address, sizeof(struct msghdr))) return -EFAULT;
    struct msghdr *user_message = (struct msghdr *)message_address;
    struct msghdr message;
    memory_copy(&message, user_message, sizeof(message));
    if (message.msg_iovlen > IOV_MAXIMUM) return -EMSGSIZE;
    struct iovec stack_vectors[IOV_ON_STACK];
    struct iovec *vectors = stack_vectors;
    if (message.msg_iovlen > IOV_ON_STACK) {
        vectors = kmalloc(message.msg_iovlen * sizeof(struct iovec));
        if (!vectors) return -ENOMEM;
    }
    int64_t result = 0;
    if (message.msg_iovlen && !user_range_valid(message.msg_iov, message.msg_iovlen * sizeof(struct iovec))) result = -EFAULT;
    else memory_copy(vectors, (const void *)message.msg_iov, message.msg_iovlen * sizeof(struct iovec));
    for (uint64_t index = 0; result == 0 && index < message.msg_iovlen; index++)
        if (vectors[index].iov_len && !user_range_valid(vectors[index].iov_base, vectors[index].iov_len)) result = -EFAULT;
    if (result < 0) goto done;
    if (!is_family_socket(file)) {
        result = unix_message_transfer(file, &message, vectors, flags, sending);
        if (!sending && result >= 0) {
            user_message->msg_flags = message.msg_flags;
            user_message->msg_namelen = 0;
            user_message->msg_controllen = message.msg_controllen;
        }
        goto done;
    }
    socket_message_t socket_message = { .vectors = vectors, .vector_count = message.msg_iovlen };
    if (sending) {
        if (message.msg_name && message.msg_namelen) {
            result = copy_address_in(message.msg_name, message.msg_namelen, socket_message.address);
            if (result < 0) goto done;
            socket_message.address_length = message.msg_namelen;
        }
        result = deliver_looped_back_frames(family_of(file)->send(file, &socket_message, (int)flags));
        goto done;
    }
    if (message.msg_control && message.msg_controllen) {
        if (!user_range_valid(message.msg_control, message.msg_controllen)) { result = -EFAULT; goto done; }
        socket_message.control = message.msg_control;
        socket_message.control_capacity = message.msg_controllen;
    }
    result = family_of(file)->receive(file, &socket_message, (int)flags);
    if (result < 0) goto done;
    if (message.msg_name) {
        uint32_t copied = message.msg_namelen < socket_message.address_length ? message.msg_namelen : socket_message.address_length;
        if (copied && !user_range_valid(message.msg_name, copied)) { result = -EFAULT; goto done; }
        memory_copy((void *)message.msg_name, socket_message.address, copied);
        user_message->msg_namelen = socket_message.address_length;
    }
    user_message->msg_controllen = socket_message.control_length;
    user_message->msg_flags = socket_message.flags;
done:
    if (vectors != stack_vectors) kfree(vectors);
    return result;
}

static int64_t sys_sendmsg(int64_t fd, uint64_t message, uint64_t flags) {
    int64_t error = 0;
    open_file_t *file = socket_file(fd, &error);
    return file ? message_transfer(file, message, flags, 1) : error;
}

static int64_t sys_recvmsg(int64_t fd, uint64_t message, uint64_t flags) {
    int64_t error = 0;
    open_file_t *file = socket_file(fd, &error);
    return file ? message_transfer(file, message, flags, 0) : error;
}

/* sendmmsg/recvmmsg: one message_transfer per entry; an error after the first message ends the batch quietly, as on Linux. */
static int64_t multiple_message_transfer(int64_t fd, uint64_t vector, uint64_t count, uint64_t flags, uint64_t timeout_address,
                                         int sending) {
    int64_t error = 0;
    open_file_t *file = socket_file(fd, &error);
    if (!file) return error;
    if (count > IOV_MAXIMUM) count = IOV_MAXIMUM;
    if (count && !user_range_valid(vector, count * sizeof(struct mmsghdr))) return -EFAULT;
    uint64_t deadline = 0;
    if (timeout_address) {
        if (!user_range_valid(timeout_address, sizeof(struct timespec))) return -EFAULT;
        struct timespec timeout;
        memory_copy(&timeout, (const void *)timeout_address, sizeof(timeout));
        if (timeout.tv_sec < 0 || timeout.tv_nsec < 0 || timeout.tv_nsec >= 1000000000) return -EINVAL;
        deadline = system_timer_nanoseconds() + (uint64_t)timeout.tv_sec * 1000000000ULL + (uint64_t)timeout.tv_nsec;
    }
    struct mmsghdr *messages = (struct mmsghdr *)vector;
    uint64_t done = 0;
    while (done < count) {
        uint64_t entry_flags = flags & ~(uint64_t)MSG_WAITFORONE;
        if (!sending && (flags & MSG_WAITFORONE) && done) entry_flags |= MSG_DONTWAIT;
        int64_t result = message_transfer(file, (uint64_t)&messages[done].msg_hdr, entry_flags, sending);
        if (result < 0) {
            if (!done) return result;
            break;
        }
        messages[done].msg_len = (uint32_t)result;
        done++;
        if (deadline && system_timer_nanoseconds() >= deadline) break;
    }
    return (int64_t)done;
}

static int64_t sys_sendmmsg(int64_t fd, uint64_t vector, uint64_t count, uint64_t flags) {
    return multiple_message_transfer(fd, vector, count, flags, 0, 1);
}

static int64_t sys_recvmmsg(int64_t fd, uint64_t vector, uint64_t count, uint64_t flags, uint64_t timeout) {
    return multiple_message_transfer(fd, vector, count, flags, timeout, 0);
}

static int64_t sys_shutdown(int64_t fd, uint64_t how) {
    int64_t error = 0;
    open_file_t *file = socket_file(fd, &error);
    if (!file) return error;
    if (how > SHUT_RDWR) return -EINVAL;
    if (is_family_socket(file)) {
        if (!family_of(file)->shutdown) return -EOPNOTSUPP;
        return deliver_looped_back_frames(family_of(file)->shutdown(file, (int)how));
    }
    unix_sock_t *socket = file->private_data;
    if (socket->state != SOCK_ST_CONNECTED && socket->state != SOCK_ST_DISCONNECTED) return -ENOTCONN;
    if (how != SHUT_RD) socket->write_shutdown = 1;
    linux_io_notify();
    return 0;
}

static int64_t write_socket_address(open_file_t *file, uint64_t address, uint64_t length_address, int peer) {
    uint8_t buffer[SOCKET_ADDRESS_MAXIMUM];
    uint32_t length = 0;
    if (is_family_socket(file)) {
        if (!family_of(file)->name) return -EOPNOTSUPP;
        int64_t result = family_of(file)->name(file, buffer, &length, peer);
        if (result < 0) return result;
    } else {
        unix_sock_t *socket = file->private_data;
        if (peer && !socket->peer) return -ENOTCONN;
        const char *path = peer ? socket->peer->path : socket->path;
        struct sockaddr_un unix_address = { .sun_family = AF_UNIX };
        string_copy(unix_address.sun_path, path, sizeof(unix_address.sun_path));
        length = (uint32_t)(SOCKET_ADDRESS_FAMILY_SIZE + (path[0] ? string_length(path) + 1 : 0));
        memory_copy(buffer, &unix_address, length);
    }
    if (!length_address) return -EFAULT;
    if (!address) return -EFAULT;
    return copy_address_out(address, length_address, buffer, length);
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

#define SOCKET_OPTION_MAXIMUM 256

static int64_t sys_setsockopt(int64_t fd, uint64_t level, uint64_t option, uint64_t value_address, uint64_t length) {
    int64_t error = 0;
    open_file_t *file = socket_file(fd, &error);
    if (!file) return error;
    if ((int32_t)length < 0) return -EINVAL;
    if (!is_family_socket(file)) return 0;   // AF_UNIX options are accepted and have no effect yet
    uint8_t value[SOCKET_OPTION_MAXIMUM];
    uint32_t copied = length < sizeof(value) ? (uint32_t)length : sizeof(value);
    if (copied && !user_range_valid(value_address, copied)) return -EFAULT;
    memory_copy(value, (const void *)value_address, copied);
    socket_common_t *socket = file->private_data;
    if (level == SOL_SOCKET && (option == SO_RCVTIMEO || option == SO_SNDTIMEO)) {
        struct timeval timeout;
        if (copied < sizeof(timeout)) return -EINVAL;
        memory_copy(&timeout, value, sizeof(timeout));
        if (timeout.tv_usec < 0 || timeout.tv_usec >= 1000000) return -EDOM;
        uint64_t ticks = 0;
        if (timeout.tv_sec > 0 || timeout.tv_usec > 0) {
            uint64_t nanoseconds = (uint64_t)(timeout.tv_sec < 0 ? 0 : timeout.tv_sec) * 1000000000ULL + (uint64_t)timeout.tv_usec * 1000;
            ticks = (nanoseconds + SYSTEM_TIMER_NANOSECONDS_PER_TICK - 1) / SYSTEM_TIMER_NANOSECONDS_PER_TICK;
        }
        if (option == SO_RCVTIMEO) socket->receive_timeout_ticks = ticks; else socket->send_timeout_ticks = ticks;
        return 0;
    }
    if (level == SOL_SOCKET && (option == SO_TYPE || option == SO_DOMAIN || option == SO_PROTOCOL || option == SO_ERROR ||
                                option == SO_ACCEPTCONN)) return -ENOPROTOOPT;
    return socket->family->set_option ? socket->family->set_option(file, (int)level, (int)option, value, copied) : -ENOPROTOOPT;
}

static int64_t sys_getsockopt(int64_t fd, uint64_t level, uint64_t option, uint64_t value_address, uint64_t length_address) {
    int64_t error = 0;
    open_file_t *file = socket_file(fd, &error);
    if (!file) return error;
    if (!user_range_valid(length_address, sizeof(int32_t))) return -EFAULT;
    int32_t capacity = *(int32_t *)length_address;
    if (capacity < 0) return -EINVAL;
    uint8_t value[SOCKET_OPTION_MAXIMUM];
    uint32_t length = (uint32_t)capacity < sizeof(value) ? (uint32_t)capacity : sizeof(value);
    int64_t result;
    int32_t integer = 0;
    if (!is_family_socket(file)) {
        if (length < sizeof(int32_t)) return -EINVAL;
        if (level == SOL_SOCKET && option == SO_TYPE) integer = SOCK_STREAM;
        if (level == SOL_SOCKET && option == SO_DOMAIN) integer = AF_UNIX;
        memory_copy(value, &integer, sizeof(integer));
        length = sizeof(integer);
        result = 0;
    } else {
        socket_common_t *socket = file->private_data;
        int generic = level == SOL_SOCKET && (option == SO_TYPE || option == SO_DOMAIN || option == SO_PROTOCOL);
        if (level == SOL_SOCKET && (option == SO_RCVTIMEO || option == SO_SNDTIMEO)) {
            uint64_t ticks = option == SO_RCVTIMEO ? socket->receive_timeout_ticks : socket->send_timeout_ticks;
            uint64_t microseconds = ticks * (SYSTEM_TIMER_NANOSECONDS_PER_TICK / 1000);
            struct timeval timeout = { (int64_t)(microseconds / 1000000), (int64_t)(microseconds % 1000000) };
            if (length < sizeof(timeout)) return -EINVAL;
            memory_copy(value, &timeout, sizeof(timeout));
            length = sizeof(timeout);
            result = 0;
        } else if (generic) {
            if (length < sizeof(int32_t)) return -EINVAL;
            integer = option == SO_TYPE ? socket->type : option == SO_DOMAIN ? socket->domain : socket->protocol;
            memory_copy(value, &integer, sizeof(integer));
            length = sizeof(integer);
            result = 0;
        } else {
            result = socket->family->get_option ? socket->family->get_option(file, (int)level, (int)option, value, &length)
                                                : -ENOPROTOOPT;
        }
    }
    if (result < 0) return result;
    if (length && !user_range_valid(value_address, length)) return -EFAULT;
    memory_copy((void *)value_address, value, length);
    *(int32_t *)length_address = (int32_t)length;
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
    SYSCALL(table, 299, sys_recvmmsg);
    SYSCALL(table, 307, sys_sendmmsg);
}
