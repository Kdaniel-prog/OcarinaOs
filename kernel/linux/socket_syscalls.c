#include "task.h"
#include "unix_socket.h"
#include "../../kernel/vfs/dentry.h"
#include "../../kernel/mm/heap.h"
#include "../../kernel/mm/vmm.h"
#include "socket.h"
#include "network_interface.h"
#include "platform/system_timer.h"
#include <stddef.h>

#define SOCKET_ADDRESS_FAMILY_SIZE sizeof(uint16_t)
#define SOCKET_CONTROL_MAXIMUM   (128 * 1024)     /* Linux optmem_max default: larger control data gets ENOBUFS */
#define SOCKET_BOUNCE_SIZE       4096             /* AF_UNIX payload moves between user memory and the ring in chunks of this size */
#define SOCKET_SMALL_VECTOR_COUNT 8               /* Linux UIO_FASTIOV: shorter iovec arrays stay on the stack */
#define UIO_MAXIOV               1024
#define SCM_MAX_FD               253
#define OVERFLOW_ID              65534   /* Linux overflowuid and overflowgid */
#define MAX_RW_COUNT             0x7FFFF000ULL    /* Linux caps one transfer at INT_MAX rounded down to a page */

/* ── AF_UNIX stream sockets ──────────────────────────────────────────── */

/* SCM_RIGHTS files collected from one message (each holds a reference until it is queued or dropped) and SCM_CREDENTIALS. */
typedef struct {
    open_file_t *files[UNIX_PASSED_FILES_MAX];
    uint64_t     count;
    struct ucred credentials;
    int          has_credentials;
} socket_rights_t;

/* One AF_UNIX send; rights (may be NULL) go out with the first byte and belong to message_length bytes. */
typedef struct {
    const uint8_t   *data;
    uint64_t         length;
    int              no_signal;
    socket_rights_t *rights;
    uint64_t         message_length;
} unix_send_request_t;

/* The caller as SO_PEERCRED (effective IDs) or as the default SCM_CREDENTIALS (real IDs) report it. */
static struct ucred current_ucred(int effective) {
    const credentials_t *credentials = current_credentials();
    return (struct ucred){ .pid = linux_pid(linux_current_process()),
                           .uid = effective ? credentials->euid : credentials->uid,
                           .gid = effective ? credentials->egid : credentials->gid };
}

/* Records the sender's credentials and queues the files on the peer at its stream position; mappable ones also go to the Wayland server queue. */
static int rights_commit(unix_sock_t *peer, socket_rights_t *rights, uint64_t message_length) {
    peer->sender_credentials = rights && rights->has_credentials ? rights->credentials : current_ucred(0);
    if (!rights || !rights->count) return 0;
    if (peer->passed_count + rights->count > UNIX_PASSED_FILES_MAX) return -ETOOMANYREFS;
    for (uint64_t index = 0; index < rights->count; index++) {
        open_file_t *passed = rights->files[index];
        unix_passed_file_t *slot = &peer->passed[(peer->passed_head + peer->passed_count) % UNIX_PASSED_FILES_MAX];
        *slot = (unix_passed_file_t){ passed, peer->queued_total, peer->queued_total + message_length };
        peer->passed_count++;
        vnode_t *vn = passed->vnode;
        uint64_t size = 0;
        uint64_t physical = (vn && vn->ops && vn->ops->mmap_phys) ? vn->ops->mmap_phys(vn, 0, &size) : 0;
        if (physical) unix_fd_push(peer, phys_to_virt(physical), size);
    }
    rights->count = 0;
    return 0;
}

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
    count = unix_receive_limit(socket, (uint32_t)count);
    int64_t received = peek ? (int64_t)ring_peek(socket, buffer, (uint32_t)count)
                            : unix_rx_pop(socket, buffer, (uint32_t)count);
    return received;
}

static int64_t unix_send(open_file_t *file, unix_send_request_t *request) {
    unix_sock_t *socket = file->private_data;
    uint64_t sent = 0;
    if (socket->state != SOCK_ST_CONNECTED && socket->state != SOCK_ST_DISCONNECTED) return -ENOTCONN;
    while (sent < request->length) {
        if (!socket->peer || socket->write_shutdown) {
            if (!request->no_signal) {
                signal_information_t information = { .code = SI_USER, .sender_pid = linux_pid(linux_current_process()) };
                signal_send_thread(linux_current_thread(), SIGPIPE, &information);
            }
            return sent ? (int64_t)sent : -EPIPE;
        }
        int result = file_wait_ready(file, POLLOUT);
        if (result < 0) return sent ? (int64_t)sent : result;
        if (!socket->peer) continue;
        result = rights_commit(socket->peer, request->rights, request->message_length);
        if (result < 0) return sent ? (int64_t)sent : result;
        uint64_t chunk = request->length - sent;
        if (chunk > UNIX_BUF_SZ) chunk = UNIX_BUF_SZ;
        sent += (uint64_t)unix_rx_push(socket->peer, request->data + sent, (uint32_t)chunk);
    }
    return (int64_t)sent;
}

/* read() has no control buffer: files passed with the bytes it consumed are closed, as in Linux. */
static int64_t unix_read(open_file_t *file, void *buffer, uint64_t count) {
    int64_t received = unix_receive(file, buffer, count, 0);
    unix_passed_discard(file->private_data);
    return received;
}

static int64_t unix_write(open_file_t *file, const void *buffer, uint64_t count) {
    unix_send_request_t request = { .data = buffer, .length = count };
    return unix_send(file, &request);
}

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

/* ── Socket families: shared helpers ─────────────────────────────────── */

static int is_family_socket(const open_file_t *file) { return file->operations->read == socket_file_read; }
static const socket_family_operations_t *family_of(open_file_t *file) { return ((socket_common_t *)file->private_data)->family; }

/* A process tagged "no network" (PR_OCARINA_SET_NO_NETWORK) reaches no IP peer, loopback included. */
static int network_denied(open_file_t *file) {
    int domain = ((socket_common_t *)file->private_data)->domain;
    return linux_current_process()->no_network && (domain == AF_INET || domain == AF_INET6);
}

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

int64_t socket_option_integer(const socket_option_t *option, int *result) {
    if (option->length >= sizeof(int32_t)) { memory_copy(result, option->value, sizeof(int32_t)); return 0; }
    if (option->length == 1) { *result = option->value[0]; return 0; }
    return -EINVAL;
}

int64_t socket_option_put_integer(socket_option_t *option, int integer) {
    if (option->length < sizeof(int32_t)) return -EINVAL;
    memory_copy(option->value, &integer, sizeof(int32_t));
    option->length = sizeof(int32_t);
    return 0;
}

/* ── Payload: iovecs ─────────────────────────────────────────────────── */

typedef struct {
    const struct iovec *vectors;
    uint64_t            count;
    uint64_t            index;            /* current iovec */
    uint64_t            offset;           /* bytes of it already moved */
    int                 kernel_buffers;   /* iov_base points to kernel memory */
    int                 fault;            /* the last vector_copy stopped at a user page that faulted */
} vector_cursor_t;

/* Moves up to length bytes between buffer and the iovecs; stops before the piece that faults. */
static uint64_t vector_copy(vector_cursor_t *cursor, uint8_t *buffer, uint64_t length, int to_vectors) {
    uint64_t done = 0;
    cursor->fault = 0;
    while (done < length && cursor->index < cursor->count) {
        const struct iovec *vector = &cursor->vectors[cursor->index];
        uint64_t piece = vector->iov_len - cursor->offset;
        if (piece > length - done) piece = length - done;
        uint64_t address = vector->iov_base + cursor->offset;
        if (cursor->kernel_buffers) {
            if (to_vectors) memory_copy((void *)address, buffer + done, piece);
            else memory_copy(buffer + done, (const void *)address, piece);
        } else if ((to_vectors ? copy_to_user(address, buffer + done, piece) : copy_from_user(buffer + done, address, piece)) < 0) {
            cursor->fault = 1;
            break;
        }
        done += piece;
        cursor->offset += piece;
        if (cursor->offset == vector->iov_len) { cursor->index++; cursor->offset = 0; }
    }
    return done;
}

uint64_t socket_message_length(const socket_message_t *message) {
    uint64_t total = 0;
    for (uint64_t index = 0; index < message->vector_count; index++) total += message->vectors[index].iov_len;
    return total;
}

static vector_cursor_t message_cursor(const socket_message_t *message, uint64_t offset) {
    vector_cursor_t cursor = { .vectors = message->vectors, .count = message->vector_count, .kernel_buffers = message->kernel_buffers };
    while (cursor.index < cursor.count && offset >= cursor.vectors[cursor.index].iov_len) offset -= cursor.vectors[cursor.index++].iov_len;
    cursor.offset = offset;
    return cursor;
}

uint64_t socket_message_gather(const socket_message_t *message, uint64_t offset, void *destination, uint64_t length) {
    vector_cursor_t cursor = message_cursor(message, offset);
    return vector_copy(&cursor, destination, length, 0);
}

uint64_t socket_message_scatter(socket_message_t *message, uint64_t offset, const void *source, uint64_t length) {
    vector_cursor_t cursor = message_cursor(message, offset);
    return vector_copy(&cursor, (uint8_t *)source, length, 1);
}

void socket_message_put_control(socket_message_t *message, const struct cmsghdr *control) {
    uint64_t room = message->control_capacity - message->control_length;
    if (!message->control || room < control->cmsg_len ||
        copy_to_user(message->control + message->control_length, control, control->cmsg_len) < 0) {
        message->flags |= MSG_CTRUNC;
        return;
    }
    uint64_t aligned = CMSG_ALIGN(control->cmsg_len);
    message->control_length += aligned < room ? aligned : room;
}

int64_t socket_wait(open_file_t *file, int (*ready)(open_file_t *file), int flags, int sending) {
    socket_common_t *socket = file->private_data;
    uint64_t timeout = sending ? socket->send_timeout_ticks : socket->receive_timeout_ticks;
    uint64_t deadline = timeout ? tick_count + timeout : 0;
    if (ready(file)) return 0;
    if (file_nonblocking(file) || (flags & MSG_DONTWAIT)) return -EAGAIN;
    poll_set_t set;
    poll_set_initialize(&set);
    int64_t result = 0;
    for (int pass = 0; ; pass++) {
        set.woken = 0;
        poll_set_file(&set, file, pass == 0);   // registers the socket's wait queue on the first pass
        if (ready(file)) break;
        if (set.error) { result = set.error; break; }
        if (deadline && tick_count >= deadline) { result = -EAGAIN; break; }
        // Linux restarts only waits without a timeout (sock_intr_errno).
        if (poll_set_sleep(&set, deadline) == WAIT_INTERRUPTED) { result = timeout ? -EINTR : -ERESTARTSYS; break; }
    }
    poll_set_finish(&set);
    return result;
}

/* read and write already bounced the payload into kernel memory (file_syscalls.c). */
int64_t socket_file_read(open_file_t *file, void *buffer, uint64_t count) {
    struct iovec vector = { (uint64_t)buffer, count };
    socket_message_t message = { .vectors = &vector, .vector_count = 1, .kernel_buffers = 1 };
    return family_of(file)->receive(file, &message, 0);
}

int64_t socket_file_write(open_file_t *file, const void *buffer, uint64_t count) {
    struct iovec vector = { (uint64_t)buffer, count };
    socket_message_t message = { .vectors = &vector, .vector_count = 1, .kernel_buffers = 1 };
    return deliver_looped_back_frames(family_of(file)->send(file, &message, 0));
}

/* ── Syscalls ────────────────────────────────────────────────────────── */

static int is_socket(const open_file_t *file) { return file->operations == &unix_operations || is_family_socket(file); }

static open_file_t *socket_file(int64_t fd, int64_t *error) {
    open_file_t *file = fd_get(linux_current_process()->files, (int)fd);
    if (!file) { *error = -EBADF; return NULL; }
    if (!is_socket(file)) { *error = -ENOTSOCK; return NULL; }
    return file;
}

static int install_socket(open_file_t *file, uint64_t type) {
    return fd_install(linux_current_process()->files, file, 0, (type & SOCK_CLOEXEC) != 0);
}

static void peer_credentials_set(unix_sock_t *socket, struct ucred credentials) {
    socket->peer_credentials = credentials;
    socket->has_peer_credentials = 1;
}

static int unix_socket_create(int type, uint32_t status_flags, open_file_t **file) {
    if (type != SOCK_STREAM) return -EPROTONOSUPPORT;
    unix_sock_t *socket = unix_sock_alloc();
    if (!socket) return -ENOMEM;
    *file = unix_file_create(socket, status_flags);
    if (!*file) { unix_sock_free(socket); return -ENOMEM; }
    return 0;
}

static int64_t sys_socket(uint64_t domain, uint64_t type, uint64_t protocol) {
    if (type & ~(uint64_t)(SOCK_TYPE_MASK | SOCK_NONBLOCK | SOCK_CLOEXEC)) return -EINVAL;
    int kind = (int)(type & SOCK_TYPE_MASK);
    uint32_t status = (uint32_t)type & O_NONBLOCK;
    open_file_t *file = NULL;
    int result;
    switch (domain) {
    case AF_UNIX: result = unix_socket_create(kind, status, &file); break;
    case AF_INET:
    case AF_INET6: result = inet_socket_create(&(socket_request_t){ (int)domain, kind, (int)protocol, status }, &file); break;
    case AF_NETLINK: result = netlink_socket_create(kind, (int)protocol, status, &file); break;
    case AF_PACKET:  result = packet_socket_create(kind, (int)protocol, status, &file); break;
    default:      return -EAFNOSUPPORT;
    }
    if (result < 0) return result;
    return install_socket(file, type);
}

static int64_t sys_socketpair(uint64_t domain, uint64_t type, uint64_t protocol, uint64_t pair_address) {
    (void)protocol;
    if (domain != AF_UNIX) return domain == AF_INET || domain == AF_INET6 || domain == AF_NETLINK || domain == AF_PACKET ? -EOPNOTSUPP : -EAFNOSUPPORT;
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
    peer_credentials_set(first, current_ucred(1));
    peer_credentials_set(second, current_ucred(1));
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

static int socket_address_from_user(socket_address_t *address, uint64_t user_address, uint64_t length) {
    if ((uint32_t)length > SOCKET_ADDRESS_MAXIMUM) return -EINVAL;   /* addrlen is an int: negative values are huge here */
    address->length = (uint32_t)length;
    return copy_from_user(address->bytes, user_address, address->length);
}

/* Copies at most the caller's capacity, then reports the full length; NULL stands for an empty address. */
static int socket_address_to_user(const socket_address_t *address, uint64_t user_address, uint64_t user_length_address) {
    int32_t capacity;
    if (get_user(capacity, user_length_address) < 0) return -EFAULT;
    int32_t length = address ? (int32_t)address->length : 0;
    if (capacity > length) capacity = length;
    if (capacity < 0) return -EINVAL;
    if (capacity && copy_to_user(user_address, address->bytes, (uint64_t)capacity) < 0) return -EFAULT;
    return put_user(length, user_length_address);
}

/* The socket's own address, or its peer's (Linux getname). */
static int64_t socket_address_build(open_file_t *file, int peer, socket_address_t *address) {
    memory_set(address, 0, sizeof(*address));
    if (is_family_socket(file)) return family_of(file)->name ? family_of(file)->name(file, address, peer) : -EOPNOTSUPP;
    unix_sock_t *socket = file->private_data;
    if (peer && !socket->peer) return -ENOTCONN;
    const char *path = peer ? socket->peer->path : socket->path;
    address->local.sun_family = AF_UNIX;
    string_copy(address->local.sun_path, path, sizeof(address->local.sun_path));
    address->length = (uint32_t)(SOCKET_ADDRESS_FAMILY_SIZE + (path[0] ? string_length(path) + 1 : 0));
    return 0;
}

/* Socket path in the kernel namespace: absolute file path, or "@name" for the abstract namespace. */
static int unix_address_path(const socket_address_t *address, char *path) {
    if (address->length <= SOCKET_ADDRESS_FAMILY_SIZE || address->length > sizeof(struct sockaddr_un)) return -EINVAL;
    if (address->local.sun_family != AF_UNIX) return -EINVAL;
    uint64_t path_length = address->length - SOCKET_ADDRESS_FAMILY_SIZE;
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

/* bind() on a file path creates a socket file there, like Linux mknod(S_IFSOCK); an existing name is EADDRINUSE. */
static int unix_create_socket_file(unix_sock_t *socket, const char *path) {
    dentry_t *dentry = NULL;
    int result = vfs_create(path, VFS_TYPE_SOCK | (0777 & ~linux_current_process()->umask), &dentry);
    if (result == -EEXIST) return -EADDRINUSE;
    if (result == VFS_ERROR_NOT_SUPPORTED) return -EPERM;
    if (result < 0) return result;
    vnode_retain(dentry->vnode);
    unix_sock_bind_file(socket, dentry->vnode);
    dentry_release(dentry);
    return 0;
}

/* connect() target: the listener on the socket file at path, or a listener with an abstract or kernel-side name. */
static int unix_find_listener(const char *path, unix_sock_t **listener) {
    vnode_t *node = NULL;
    int result = path[0] == '@' ? -ENOENT : vfs_lookup(path, &node);
    if (result == 0) {
        *listener = node->type == VFS_TYPE_SOCK ? unix_sock_find_bound(node) : NULL;
        vnode_release(node);
        return *listener ? 0 : -ECONNREFUSED;
    }
    *listener = unix_sock_find(path);
    if (*listener) return 0;
    return path[0] == '@' ? -ECONNREFUSED : result;
}

static int64_t sys_bind(int64_t fd, uint64_t user_address, uint64_t length) {
    int64_t error = 0;
    open_file_t *file = socket_file(fd, &error);
    if (!file) return error;
    socket_address_t address;
    int result = socket_address_from_user(&address, user_address, length);
    if (result < 0) return result;
    if (is_family_socket(file)) return family_of(file)->bind ? family_of(file)->bind(file, &address) : -EOPNOTSUPP;
    unix_sock_t *socket = file->private_data;
    if (socket->state != SOCK_ST_UNBOUND || socket->path[0]) return -EINVAL;
    char path[UNIX_PATH_MAX + 1];
    result = unix_address_path(&address, path);
    if (result < 0) return result;
    if (path[0] == '@' && unix_sock_find(path)) return -EADDRINUSE;
    if (path[0] != '@') {
        result = unix_create_socket_file(socket, path);
        if (result < 0) return result;
    }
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
    peer_credentials_set(socket, current_ucred(1));
    return 0;
}

static int64_t unix_connect(open_file_t *file, const socket_address_t *address) {
    unix_sock_t *client = file->private_data;
    if (client->state == SOCK_ST_CONNECTED) return -EISCONN;
    if (client->state != SOCK_ST_UNBOUND) return -EINVAL;
    char path[UNIX_PATH_MAX + 1];
    int result = unix_address_path(address, path);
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
    peer_credentials_set(server, current_ucred(1));
    peer_credentials_set(client, listener->peer_credentials);
    string_copy(server->path, path, UNIX_PATH_MAX);
    listener->accept_q[listener->aq_tail] = server;
    listener->aq_tail = next;
    unix_sock_wake(listener, POLLIN);
    return 0;
}

int64_t socket_connect(open_file_t *file, uint64_t user_address, uint64_t length) {
    if (!is_socket(file)) return -ENOTSOCK;
    socket_address_t address;
    int result = socket_address_from_user(&address, user_address, length);
    if (result < 0) return result;
    if (!is_family_socket(file)) return unix_connect(file, &address);
    if (!family_of(file)->connect) return -EOPNOTSUPP;
    if (network_denied(file)) return -EACCES;
    return deliver_looped_back_frames(family_of(file)->connect(file, &address));
}

static int64_t sys_connect(int64_t fd, uint64_t user_address, uint64_t length) {
    int64_t error = 0;
    open_file_t *file = socket_file(fd, &error);
    return file ? socket_connect(file, user_address, length) : error;
}

static int64_t unix_accept(open_file_t *file, uint32_t status_flags, open_file_t **accepted, socket_address_t *peer) {
    unix_sock_t *listener = file->private_data;
    if (listener->state != SOCK_ST_LISTENING) return -EINVAL;
    int result = file_wait_ready(file, POLLIN);
    if (result < 0) return result;
    unix_sock_t *server = listener->accept_q[listener->aq_head];
    listener->aq_head = (listener->aq_head + 1) % UNIX_ACCEPT_Q;
    *accepted = unix_file_create(server, status_flags);
    if (!*accepted) { unix_release(&(open_file_t){ .private_data = server }); return -ENOMEM; }
    int64_t built = socket_address_build(*accepted, 1, peer);
    if (built < 0) open_file_release(*accepted);
    return built;
}

/* Like Linux, a fault writing the peer address drops the new connection and returns -EFAULT. */
int64_t socket_accept(open_file_t *file, const socket_accept_t *request, open_file_t **accepted) {
    if (!is_socket(file)) return -ENOTSOCK;
    socket_address_t peer = { .length = 0 };
    uint32_t status = (uint32_t)request->flags & O_NONBLOCK;
    int64_t result;
    if (!is_family_socket(file)) result = unix_accept(file, status, accepted, &peer);
    else if (family_of(file)->accept) result = family_of(file)->accept(file, status, accepted, &peer);
    else result = -EOPNOTSUPP;
    if (result < 0 || !request->user_address) return result;
    result = socket_address_to_user(&peer, request->user_address, request->user_length_address);
    if (result < 0) open_file_release(*accepted);
    return result;
}

static int64_t sys_accept4(int64_t fd, uint64_t user_address, uint64_t user_length_address, uint64_t flags) {
    if (flags & ~(uint64_t)(SOCK_CLOEXEC | SOCK_NONBLOCK)) return -EINVAL;
    int64_t error = 0;
    open_file_t *file = socket_file(fd, &error);
    if (!file) return error;
    open_file_t *accepted;
    int64_t result = socket_accept(file, &(socket_accept_t){ user_address, user_length_address, flags }, &accepted);
    return result < 0 ? result : install_socket(accepted, flags);
}

static int64_t sys_accept(int64_t fd, uint64_t address, uint64_t length_address) {
    return sys_accept4(fd, address, length_address, 0);
}

/* ── One send or receive call ────────────────────────────────────────── */

typedef struct {
    open_file_t    *file;
    uint64_t        user_header;   /* the caller's msghdr; 0 for sendto and recvfrom */
    struct msghdr   header;        /* kernel copy; sendto fills in only the name */
    vector_cursor_t cursor;
    uint64_t        total;         /* payload bytes over all iovecs */
    uint64_t        flags;
} message_call_t;

/* Linux import_iovec: one copy of the array, EINVAL for a negative length, EFAULT for a range outside user space. */
static int vector_import(message_call_t *call, struct iovec *small_vectors) {
    uint64_t count = call->header.msg_iovlen;
    struct iovec *vectors = small_vectors;
    if (count > SOCKET_SMALL_VECTOR_COUNT) {
        vectors = kmalloc(count * sizeof(struct iovec));
        if (!vectors) return -ENOMEM;
    }
    int result = copy_from_user(vectors, call->header.msg_iov, count * sizeof(struct iovec));
    call->total = 0;
    for (uint64_t index = 0; result == 0 && index < count; index++) {
        struct iovec *vector = &vectors[index];
        if ((int64_t)vector->iov_len < 0) { result = -EINVAL; break; }
        if (vector->iov_len && !user_range_valid(vector->iov_base, vector->iov_len)) { result = -EFAULT; break; }
        if (vector->iov_len > MAX_RW_COUNT - call->total) vector->iov_len = MAX_RW_COUNT - call->total;
        call->total += vector->iov_len;
    }
    if (result < 0) {
        if (vectors != small_vectors) kfree(vectors);
        return result;
    }
    call->cursor = (vector_cursor_t){ .vectors = vectors, .count = count };
    return 0;
}

/* Linux __copy_msghdr: one copy of the header, then the iovec array once. */
static int message_import(message_call_t *call, struct iovec *small_vectors) {
    struct msghdr *header = &call->header;
    if (copy_from_user(header, call->user_header, sizeof(*header)) < 0) return -EFAULT;
    if (!header->msg_name) header->msg_namelen = 0;
    if ((int32_t)header->msg_namelen < 0) return -EINVAL;
    if (header->msg_namelen > SOCKET_ADDRESS_MAXIMUM) header->msg_namelen = SOCKET_ADDRESS_MAXIMUM;
    if (header->msg_iovlen > UIO_MAXIOV) return -EMSGSIZE;
    return vector_import(call, small_vectors);
}

/* AF_UNIX transfers with MSG_DONTWAIT applied to this call only. */
static int64_t unix_send_chunk(open_file_t *file, unix_send_request_t *request, uint64_t flags) {
    uint32_t saved = file->status_flags;
    if (flags & MSG_DONTWAIT) file->status_flags |= O_NONBLOCK;
    request->no_signal = (flags & MSG_NOSIGNAL) != 0;
    int64_t result = unix_send(file, request);
    file->status_flags = saved;
    return result;
}

static int64_t unix_receive_chunk(open_file_t *file, void *buffer, uint64_t length, uint64_t flags) {
    uint32_t saved = file->status_flags;
    if (flags & MSG_DONTWAIT) file->status_flags |= O_NONBLOCK;
    int64_t result = unix_receive(file, buffer, length, (flags & MSG_PEEK) != 0);
    file->status_flags = saved;
    return result;
}

static void rights_release(socket_rights_t *rights) {
    while (rights->count) open_file_release(rights->files[--rights->count]);
}

/* Linux scm_check_creds: only your own process, and IDs you could switch to, unless capable. */
static int credentials_claim_permitted(const struct ucred *claim) {
    const credentials_t *own = current_credentials();
    if (claim->pid != linux_pid(linux_current_process()) && !capable(CAP_SYS_ADMIN)) return -EPERM;
    if (claim->uid != own->uid && claim->uid != own->euid && claim->uid != own->suid && !capable(CAP_SETUID)) return -EPERM;
    if (claim->gid != own->gid && claim->gid != own->egid && claim->gid != own->sgid && !capable(CAP_SETGID)) return -EPERM;
    return 0;
}

static int credentials_collect(const uint8_t *message, const struct cmsghdr *header, socket_rights_t *rights) {
    if (header->cmsg_len != CMSG_LEN(sizeof(struct ucred))) return -EINVAL;
    memory_copy(&rights->credentials, message + sizeof(struct cmsghdr), sizeof(struct ucred));
    rights->has_credentials = 1;
    return credentials_claim_permitted(&rights->credentials);
}

/* Parses the kernel copy of the control data (Linux __scm_send): -EINVAL for a bad header, -EBADF for a bad fd. */
static int rights_collect(const uint8_t *control, uint64_t length, socket_rights_t *rights) {
    uint64_t offset = 0;
    while (offset + sizeof(struct cmsghdr) <= length) {
        struct cmsghdr header;
        memory_copy(&header, control + offset, sizeof(header));
        if (header.cmsg_len < sizeof(struct cmsghdr) || header.cmsg_len > length - offset) return -EINVAL;
        if (header.cmsg_level == SOL_SOCKET && header.cmsg_type == SCM_CREDENTIALS) {
            int result = credentials_collect(control + offset, &header, rights);
            if (result < 0) return result;
        }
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

/* AF_UNIX: sends the iovec payload in bounce-buffer chunks; the rights go out with the first byte (none for 0 bytes). */
static int64_t unix_send_payload(message_call_t *call, socket_rights_t *rights) {
    uint64_t bounce_size = call->total < SOCKET_BOUNCE_SIZE ? call->total : SOCKET_BOUNCE_SIZE;
    uint8_t *bounce = bounce_size ? kmalloc(bounce_size) : NULL;
    if (bounce_size && !bounce) return -ENOMEM;
    int64_t sent = 0;
    for (;;) {
        uint64_t filled = vector_copy(&call->cursor, bounce, bounce_size, 0);
        int fault = call->cursor.fault;
        if (fault && !filled) { if (!sent) sent = -EFAULT; break; }
        if (!filled) break;
        unix_send_request_t request = { .data = bounce, .length = filled, .rights = rights, .message_length = call->total };
        int64_t result = unix_send_chunk(call->file, &request, call->flags);
        if (result < 0) { if (!sent) sent = result; break; }
        sent += result;
        if ((uint64_t)result < filled || fault) break;
    }
    kfree(bounce);
    return sent;
}

/* AF_UNIX: receives into the bounce buffer and copies out; data is peeked first and only consumed once copied. */
static int64_t unix_receive_payload(message_call_t *call) {
    uint64_t total = call->total, flags = call->flags;
    uint64_t bounce_size = total < SOCKET_BOUNCE_SIZE ? total : SOCKET_BOUNCE_SIZE;
    uint8_t *bounce = bounce_size ? kmalloc(bounce_size) : NULL;
    if (bounce_size && !bounce) return -ENOMEM;
    unix_sock_t *socket = call->file->private_data;
    int consume_after_copy = !(flags & MSG_PEEK);
    int64_t received = 0;
    do {
        uint64_t wanted = total - (uint64_t)received;
        if (wanted > bounce_size) wanted = bounce_size;
        uint64_t chunk_flags = (received ? flags | MSG_DONTWAIT : flags) | MSG_PEEK;
        int64_t result = unix_receive_chunk(call->file, bounce, wanted, chunk_flags);
        if (result <= 0) { if (!received) received = result; break; }
        uint64_t copied = vector_copy(&call->cursor, bounce, (uint64_t)result, 1);
        if (consume_after_copy && copied) {
            unix_rx_pop(socket, bounce, (uint32_t)copied);
        }
        received += (int64_t)copied;
        if (call->cursor.fault) { if (!received) received = -EFAULT; break; }
        if ((uint64_t)result < wanted) break;
    } while ((uint64_t)received < total && consume_after_copy);
    kfree(bounce);
    return received;
}

/* Linux ____sys_sendmsg: control data over optmem_max gets ENOBUFS, and it is copied in once. */
static int control_import(const struct msghdr *header, uint8_t **control) {
    *control = NULL;
    if (header->msg_controllen > SOCKET_CONTROL_MAXIMUM) return -ENOBUFS;
    if (!header->msg_controllen) return 0;
    *control = kmalloc(header->msg_controllen);
    if (!*control) return -ENOBUFS;
    if (copy_from_user(*control, header->msg_control, header->msg_controllen) < 0) {
        kfree(*control);
        *control = NULL;
        return -EFAULT;
    }
    return 0;
}

/* Linux rejects a destination address on a stream socket: EISCONN when connected, else EOPNOTSUPP. */
static int stream_destination_check(open_file_t *file, uint64_t name_length) {
    if (!name_length) return 0;
    return ((unix_sock_t *)file->private_data)->state == SOCK_ST_CONNECTED ? -EISCONN : -EOPNOTSUPP;
}

/* Socket families copy the payload straight from the user iovecs; they take no control data yet. */
static int64_t family_send(message_call_t *call, const socket_address_t *destination) {
    if (destination->length && network_denied(call->file)) return -EACCES;
    socket_message_t message = { .vectors = call->cursor.vectors, .vector_count = call->cursor.count, .address = *destination };
    return deliver_looped_back_frames(family_of(call->file)->send(call->file, &message, (int)call->flags));
}

static int64_t send_message(message_call_t *call) {
    socket_address_t destination = { .length = 0 };
    int64_t result = 0;
    if (call->header.msg_namelen) result = socket_address_from_user(&destination, call->header.msg_name, call->header.msg_namelen);
    uint8_t *control = NULL;
    if (result == 0) result = control_import(&call->header, &control);
    if (result < 0) return result;
    if (is_family_socket(call->file)) {
        kfree(control);
        return family_send(call, &destination);
    }
    socket_rights_t rights = { .count = 0 };
    result = rights_collect(control, call->header.msg_controllen, &rights);
    kfree(control);
    if (result == 0) result = stream_destination_check(call->file, call->header.msg_namelen);
    if (result == 0) result = unix_send_payload(call, &rights);
    rights_release(&rights);
    return result;
}

/* The payload of one receive; message returns the source address, the control length and msg_flags. */
static int64_t receive_payload(message_call_t *call, socket_message_t *message) {
    memory_set(message, 0, sizeof(*message));
    if (!is_family_socket(call->file)) return unix_receive_payload(call);
    message->vectors = call->cursor.vectors;
    message->vector_count = call->cursor.count;
    message->control = call->header.msg_control;
    message->control_capacity = call->header.msg_control ? call->header.msg_controllen : 0;
    return family_of(call->file)->receive(call->file, message, (int)call->flags);
}

/* Builds the SCM_RIGHTS message in kernel memory; if it cannot be copied out the new descriptors are closed again. */
static void receive_rights(unix_sock_t *socket, struct msghdr *message, uint64_t flags, uint64_t read_end) {
    uint64_t capacity = message->msg_control ? message->msg_controllen : 0;
    message->msg_controllen = 0;
    int ready = unix_passed_ready(socket, read_end);
    if (!ready) return;
    int peek = (flags & MSG_PEEK) != 0;
    if (capacity < sizeof(struct cmsghdr) + sizeof(int32_t)) {
        if (!peek) unix_passed_discard(socket);
        message->msg_flags |= MSG_CTRUNC;
        return;
    }
    struct {
        struct cmsghdr header;
        int32_t        fds[UNIX_PASSED_FILES_MAX];
    } control;
    uint64_t fit = (capacity - sizeof(struct cmsghdr)) / sizeof(int32_t);
    uint64_t delivered = 0;
    fd_table_t *files = linux_current_process()->files;
    for (int index = 0; index < ready; index++) {
        open_file_t *passed = peek ? socket->passed[(socket->passed_head + index) % UNIX_PASSED_FILES_MAX].file
                                   : unix_passed_take(socket);
        if (peek) open_file_retain(passed);   /* MSG_PEEK installs new descriptors and leaves the files queued */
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

/* SO_PASSCRED: SCM_CREDENTIALS of the sender comes first, as Linux scm_recv puts it; returns the control bytes used. */
static uint64_t receive_credentials(const unix_sock_t *socket, struct msghdr *message) {
    uint64_t capacity = message->msg_control ? message->msg_controllen : 0;
    if (capacity < CMSG_LEN(sizeof(struct ucred))) { message->msg_flags |= MSG_CTRUNC; return 0; }
    struct {
        struct cmsghdr header;
        struct ucred   credentials;
    } control = { { CMSG_LEN(sizeof(struct ucred)), SOL_SOCKET, SCM_CREDENTIALS }, socket->sender_credentials };
    if (copy_to_user(message->msg_control, &control, sizeof(control)) < 0) { message->msg_flags |= MSG_CTRUNC; return 0; }
    uint64_t used = CMSG_SPACE(sizeof(struct ucred));
    return used < capacity ? used : capacity;
}

static void receive_control(unix_sock_t *socket, struct msghdr *header, uint64_t flags, uint64_t read_end) {
    header->msg_flags = 0;
    uint64_t used = socket->pass_credentials ? receive_credentials(socket, header) : 0;
    struct msghdr rest = *header;
    if (used) { rest.msg_control += used; rest.msg_controllen -= used; }
    receive_rights(socket, &rest, flags, read_end);
    header->msg_flags |= rest.msg_flags;
    header->msg_controllen = used + rest.msg_controllen;
}

static int64_t receive_message(message_call_t *call) {
    socket_message_t message;
    int64_t received = receive_payload(call, &message);
    if (received < 0) return received;
    struct msghdr *header = &call->header;
    if (is_family_socket(call->file)) {
        header->msg_flags = message.flags;
        header->msg_controllen = message.control_length;
    } else {
        unix_sock_t *socket = call->file->private_data;
        uint64_t read_end = socket->received_total + ((call->flags & MSG_PEEK) ? (uint64_t)received : 0);
        receive_control(socket, header, call->flags, read_end);
    }
    if (header->msg_name &&
        socket_address_to_user(&message.address, header->msg_name, call->user_header + offsetof(struct msghdr, msg_namelen)) < 0)
        return -EFAULT;
    if (put_user(header->msg_flags, call->user_header + offsetof(struct msghdr, msg_flags)) < 0 ||
        put_user(header->msg_controllen, call->user_header + offsetof(struct msghdr, msg_controllen)) < 0)
        return -EFAULT;
    return received;
}

/* ── send / receive syscalls ─────────────────────────────────────────── */

/* A send or receive of one user buffer: the vector lives in the caller's frame. */
static int single_buffer_call(message_call_t *call, struct iovec *vector, const socket_transfer_t *transfer) {
    uint64_t length = transfer->length > MAX_RW_COUNT ? MAX_RW_COUNT : transfer->length;
    if (length && !user_range_valid(transfer->buffer, length)) return -EFAULT;
    *vector = (struct iovec){ .iov_base = transfer->buffer, .iov_len = length };
    *call = (message_call_t){ .file = transfer->file, .cursor = { .vectors = vector, .count = 1 }, .total = length,
                              .flags = transfer->flags };
    return is_socket(transfer->file) ? 0 : -ENOTSOCK;
}

int64_t socket_send(const socket_transfer_t *transfer) {
    struct iovec vector;
    message_call_t call;
    int result = single_buffer_call(&call, &vector, transfer);
    return result < 0 ? result : send_message(&call);
}

int64_t socket_receive(const socket_transfer_t *transfer) {
    struct iovec vector;
    message_call_t call;
    socket_message_t message;
    int result = single_buffer_call(&call, &vector, transfer);
    return result < 0 ? result : receive_payload(&call, &message);
}

static int64_t sys_sendto(int64_t fd, uint64_t buffer, uint64_t length, uint64_t flags, uint64_t user_address,
                          uint64_t address_length) {
    int64_t error = 0;
    open_file_t *file = socket_file(fd, &error);
    if (!file) return error;
    struct iovec vector;
    message_call_t call;
    int result = single_buffer_call(&call, &vector, &(socket_transfer_t){ file, buffer, length, flags });
    if (result < 0) return result;
    if (user_address) {
        if ((uint32_t)address_length > SOCKET_ADDRESS_MAXIMUM) return -EINVAL;
        call.header.msg_name = user_address;
        call.header.msg_namelen = (uint32_t)address_length;
    }
    return send_message(&call);
}

static int64_t sys_recvfrom(int64_t fd, uint64_t buffer, uint64_t length, uint64_t flags, uint64_t user_address,
                            uint64_t user_length_address) {
    int64_t error = 0;
    open_file_t *file = socket_file(fd, &error);
    if (!file) return error;
    struct iovec vector;
    message_call_t call;
    socket_message_t message;
    int result = single_buffer_call(&call, &vector, &(socket_transfer_t){ file, buffer, length, flags });
    if (result < 0) return result;
    int64_t received = receive_payload(&call, &message);
    if (received >= 0 && user_address) {
        result = socket_address_to_user(&message.address, user_address, user_length_address);
        if (result < 0) return result;
    }
    return received;
}

static int64_t message_transfer(open_file_t *file, uint64_t user_header, uint64_t flags, int sending) {
    message_call_t call = { .file = file, .user_header = user_header, .flags = flags };
    struct iovec small_vectors[SOCKET_SMALL_VECTOR_COUNT];
    int64_t result = message_import(&call, small_vectors);
    if (result < 0) return result;
    result = sending ? send_message(&call) : receive_message(&call);
    if (call.cursor.vectors != small_vectors) kfree((void *)call.cursor.vectors);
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

/* One sendmmsg or recvmmsg call. */
typedef struct {
    uint64_t messages;   /* user struct mmsghdr array */
    uint64_t count;
    uint64_t flags;
    uint64_t deadline;   /* recvmmsg timeout in system timer nanoseconds, 0 = none */
} message_batch_t;

/* One message_transfer per entry; an error after the first message ends the batch quietly, as on Linux. */
static int64_t message_batch_transfer(int64_t fd, message_batch_t *batch, int sending) {
    int64_t error = 0;
    open_file_t *file = socket_file(fd, &error);
    if (!file) return error;
    if (batch->count > UIO_MAXIOV) batch->count = UIO_MAXIOV;
    uint64_t done = 0;
    while (done < batch->count) {
        uint64_t entry = batch->messages + done * sizeof(struct mmsghdr);
        uint64_t entry_flags = batch->flags & ~(uint64_t)MSG_WAITFORONE;
        if (!sending && (batch->flags & MSG_WAITFORONE) && done) entry_flags |= MSG_DONTWAIT;
        int64_t result = message_transfer(file, entry + offsetof(struct mmsghdr, msg_hdr), entry_flags, sending);
        if (result >= 0 && put_user((uint32_t)result, entry + offsetof(struct mmsghdr, msg_len)) < 0) result = -EFAULT;
        if (result < 0) return done ? (int64_t)done : result;
        done++;
        if (batch->deadline && system_timer_nanoseconds() >= batch->deadline) break;
    }
    return (int64_t)done;
}

static int64_t sys_sendmmsg(int64_t fd, uint64_t messages, uint64_t count, uint64_t flags) {
    message_batch_t batch = { .messages = messages, .count = count, .flags = flags };
    return message_batch_transfer(fd, &batch, 1);
}

static int64_t sys_recvmmsg(int64_t fd, uint64_t messages, uint64_t count, uint64_t flags, uint64_t timeout_address) {
    message_batch_t batch = { .messages = messages, .count = count, .flags = flags };
    if (timeout_address) {
        struct timespec timeout;
        if (copy_from_user(&timeout, timeout_address, sizeof(timeout)) < 0) return -EFAULT;
        if (timeout.tv_sec < 0 || timeout.tv_nsec < 0 || timeout.tv_nsec >= 1000000000) return -EINVAL;
        batch.deadline = system_timer_nanoseconds() + (uint64_t)timeout.tv_sec * 1000000000ULL + (uint64_t)timeout.tv_nsec;
    }
    return message_batch_transfer(fd, &batch, 0);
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
    if (socket->peer) unix_sock_wake(socket->peer, POLLIN | POLLHUP);
    unix_sock_wake(socket, LINUX_WAKE_ALL);
    return 0;
}

static int64_t socket_name_to_user(int64_t fd, uint64_t user_address, uint64_t user_length_address, int peer) {
    int64_t error = 0;
    open_file_t *file = socket_file(fd, &error);
    if (!file) return error;
    socket_address_t address;
    int64_t result = socket_address_build(file, peer, &address);
    if (result < 0) return result;
    return socket_address_to_user(&address, user_address, user_length_address);
}

static int64_t sys_getsockname(int64_t fd, uint64_t address, uint64_t length_address) {
    return socket_name_to_user(fd, address, length_address, 0);
}

static int64_t sys_getpeername(int64_t fd, uint64_t address, uint64_t length_address) {
    return socket_name_to_user(fd, address, length_address, 1);
}

/* ── Socket options ──────────────────────────────────────────────────── */

static int is_timeout_option(const socket_option_t *option) {
    return option->level == SOL_SOCKET && (option->name == SO_RCVTIMEO || option->name == SO_SNDTIMEO);
}

static int64_t family_set_option(open_file_t *file, const socket_option_t *option) {
    socket_common_t *socket = file->private_data;
    if (is_timeout_option(option)) {
        struct timeval timeout;
        if (option->length < sizeof(timeout)) return -EINVAL;
        memory_copy(&timeout, option->value, sizeof(timeout));
        if (timeout.tv_usec < 0 || timeout.tv_usec >= 1000000) return -EDOM;
        uint64_t ticks = 0;
        if (timeout.tv_sec > 0 || timeout.tv_usec > 0) {
            uint64_t nanoseconds = (uint64_t)(timeout.tv_sec < 0 ? 0 : timeout.tv_sec) * 1000000000ULL + (uint64_t)timeout.tv_usec * 1000;
            ticks = (nanoseconds + SYSTEM_TIMER_NANOSECONDS_PER_TICK - 1) / SYSTEM_TIMER_NANOSECONDS_PER_TICK;
        }
        if (option->name == SO_RCVTIMEO) socket->receive_timeout_ticks = ticks; else socket->send_timeout_ticks = ticks;
        return 0;
    }
    if (option->level == SOL_SOCKET && (option->name == SO_TYPE || option->name == SO_DOMAIN || option->name == SO_PROTOCOL ||
                                        option->name == SO_ERROR || option->name == SO_ACCEPTCONN)) return -ENOPROTOOPT;
    return socket->family->set_option ? socket->family->set_option(file, option) : -ENOPROTOOPT;
}

/* SO_PASSCRED takes effect; other AF_UNIX options are accepted and have no effect yet. */
static int64_t unix_set_option(unix_sock_t *socket, const socket_option_t *option) {
    if (option->level != SOL_SOCKET || option->name != SO_PASSCRED) return 0;
    int enabled = 0;
    int64_t result = socket_option_integer(option, &enabled);
    if (result == 0) socket->pass_credentials = enabled != 0;
    return result;
}

static int64_t sys_setsockopt(int64_t fd, uint64_t level, uint64_t name, uint64_t value_address, uint64_t length) {
    int64_t error = 0;
    open_file_t *file = socket_file(fd, &error);
    if (!file) return error;
    if ((int32_t)length < 0) return -EINVAL;
    socket_option_t option = { .level = (int)level, .name = (int)name };
    option.length = (uint32_t)length < sizeof(option.value) ? (uint32_t)length : sizeof(option.value);
    if (copy_from_user(option.value, value_address, option.length) < 0) return -EFAULT;
    return is_family_socket(file) ? family_set_option(file, &option) : unix_set_option(file->private_data, &option);
}

/* AF_UNIX reports its type, domain and credentials, other options read as 0; a short buffer gets a truncated value. */
static int64_t unix_get_option(const unix_sock_t *socket, socket_option_t *option) {
    int32_t value = 0;
    if (option->level == SOL_SOCKET && option->name == SO_PEERCRED) {
        struct ucred credentials = socket->has_peer_credentials ? socket->peer_credentials
                                 : (struct ucred){ .pid = 0, .uid = OVERFLOW_ID, .gid = OVERFLOW_ID };
        if (option->length > sizeof(credentials)) option->length = sizeof(credentials);
        memory_copy(option->value, &credentials, option->length);
        return 0;
    }
    if (option->level == SOL_SOCKET && option->name == SO_PASSCRED) value = socket->pass_credentials;
    if (option->level == SOL_SOCKET && option->name == SO_TYPE) value = SOCK_STREAM;
    if (option->level == SOL_SOCKET && option->name == SO_DOMAIN) value = AF_UNIX;
    if (option->length > sizeof(value)) option->length = sizeof(value);
    memory_copy(option->value, &value, option->length);
    return 0;
}

static int64_t family_get_option(open_file_t *file, socket_option_t *option) {
    socket_common_t *socket = file->private_data;
    if (is_timeout_option(option)) {
        uint64_t ticks = option->name == SO_RCVTIMEO ? socket->receive_timeout_ticks : socket->send_timeout_ticks;
        uint64_t microseconds = ticks * (SYSTEM_TIMER_NANOSECONDS_PER_TICK / 1000);
        struct timeval timeout = { (int64_t)(microseconds / 1000000), (int64_t)(microseconds % 1000000) };
        if (option->length < sizeof(timeout)) return -EINVAL;
        memory_copy(option->value, &timeout, sizeof(timeout));
        option->length = sizeof(timeout);
        return 0;
    }
    if (option->level == SOL_SOCKET && option->name == SO_TYPE) return socket_option_put_integer(option, socket->type);
    if (option->level == SOL_SOCKET && option->name == SO_DOMAIN) return socket_option_put_integer(option, socket->domain);
    if (option->level == SOL_SOCKET && option->name == SO_PROTOCOL) return socket_option_put_integer(option, socket->protocol);
    return socket->family->get_option ? socket->family->get_option(file, option) : -ENOPROTOOPT;
}

static int64_t sys_getsockopt(int64_t fd, uint64_t level, uint64_t name, uint64_t value_address, uint64_t length_address) {
    int64_t error = 0;
    open_file_t *file = socket_file(fd, &error);
    if (!file) return error;
    int32_t capacity;
    if (get_user(capacity, length_address) < 0) return -EFAULT;
    if (capacity < 0) return -EINVAL;
    socket_option_t option = { .level = (int)level, .name = (int)name };
    option.length = (uint32_t)capacity < sizeof(option.value) ? (uint32_t)capacity : sizeof(option.value);
    int64_t result = is_family_socket(file) ? family_get_option(file, &option) : unix_get_option(file->private_data, &option);
    if (result < 0) return result;
    if (copy_to_user(value_address, option.value, option.length) < 0) return -EFAULT;
    return put_user((int32_t)option.length, length_address);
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
