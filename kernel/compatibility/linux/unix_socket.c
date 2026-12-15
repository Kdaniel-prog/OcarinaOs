/* AF_UNIX sockets (heap-allocated) and path namespace; see docs/linux-abi.md. */
#include "unix_socket.h"
#include "platform/serial.h"
#include "fd.h"
#include "linux_uapi.h"
#include "../../core/kernel_services.h"
#include "../../mm/heap.h"
#include "cpu/spinlock.h"
#include "../../vfs/vfs.h"
#include <stddef.h>

static unix_sock_t *live_sockets;
static spinlock_t   live_sockets_lock = SPINLOCK_INITIALIZER;

#define BOUND_SOCKET_BUCKETS 64
static unix_sock_t *bound_sockets[BOUND_SOCKET_BUCKETS];   /* sockets bound to a socket file, hashed by vnode */

static unix_sock_t **bound_bucket(const struct vnode *vnode) {
    return &bound_sockets[((uint64_t)vnode / sizeof(vnode_t)) % BOUND_SOCKET_BUCKETS];
}

static void bound_socket_remove(unix_sock_t *socket) {
    unix_sock_t **link = bound_bucket(socket->bound_vnode);
    while (*link != socket) link = &(*link)->bound_next;
    *link = socket->bound_next;
}

unix_sock_t *unix_sock_alloc(void) {
    unix_sock_t *socket = kmalloc(sizeof(unix_sock_t));
    uint8_t *ring = kmalloc(UNIX_BUF_SZ);
    if (!socket || !ring) {
        kfree(socket);
        kfree(ring);
        serial_puts("[UNIX] out of memory for a socket\n");
        return (void*)0;
    }
    uint8_t *bytes = (uint8_t *)socket;
    for (uint64_t index = 0; index < sizeof(unix_sock_t); index++) bytes[index] = 0;
    socket->state = SOCK_ST_UNBOUND;
    socket->rx_buf = ring;
    uint64_t flags = spinlock_acquire_save(&live_sockets_lock);
    socket->next_socket = live_sockets;
    if (live_sockets) live_sockets->previous_socket = socket;
    live_sockets = socket;
    spinlock_release_restore(&live_sockets_lock, flags);
    return socket;
}

void unix_sock_free(unix_sock_t *socket) {
    if (!socket) return;
    while (socket->passed_count) open_file_release(unix_passed_take(socket));
    uint64_t flags = spinlock_acquire_save(&live_sockets_lock);
    if (socket->bound_vnode) bound_socket_remove(socket);
    if (socket->previous_socket) socket->previous_socket->next_socket = socket->next_socket;
    else live_sockets = socket->next_socket;
    if (socket->next_socket) socket->next_socket->previous_socket = socket->previous_socket;
    spinlock_release_restore(&live_sockets_lock, flags);
    if (socket->bound_vnode) vnode_release(socket->bound_vnode);
    kfree(socket->rx_buf);
    kfree(socket);
}

unix_sock_t *unix_sock_find(const char *path) {
    if (!path) return (void*)0;
    uint64_t flags = spinlock_acquire_save(&live_sockets_lock);
    unix_sock_t *socket = live_sockets;
    for (; socket; socket = socket->next_socket) {
        if (socket->state != SOCK_ST_LISTENING || socket->bound_vnode) continue;
        int character = 0;
        while (socket->path[character] && path[character] && socket->path[character] == path[character]) character++;
        if (socket->path[character] == path[character]) break;
    }
    spinlock_release_restore(&live_sockets_lock, flags);
    return socket;
}

void unix_sock_bind_file(unix_sock_t *socket, struct vnode *vnode) {
    uint64_t flags = spinlock_acquire_save(&live_sockets_lock);
    socket->bound_vnode = vnode;
    unix_sock_t **bucket = bound_bucket(vnode);
    socket->bound_next = *bucket;
    *bucket = socket;
    spinlock_release_restore(&live_sockets_lock, flags);
}

unix_sock_t *unix_sock_find_bound(const struct vnode *vnode) {
    uint64_t flags = spinlock_acquire_save(&live_sockets_lock);
    unix_sock_t *socket = *bound_bucket(vnode);
    while (socket && socket->bound_vnode != vnode) socket = socket->bound_next;
    spinlock_release_restore(&live_sockets_lock, flags);
    return socket && socket->state == SOCK_ST_LISTENING ? socket : (void*)0;
}

void unix_sock_wake(unix_sock_t *socket, int events) {
    linux_wait_queue_wake(&socket->queue, events);
    if (!socket->has_file) kernel_services_request(KERNEL_SERVICE_WAYLAND);
}

int unix_rx_push(unix_sock_t *socket, const uint8_t *data, uint32_t length) {
    uint32_t written = 0;
    while (written < length) {
        uint32_t next = (socket->rx_tail + 1) % UNIX_BUF_SZ;
        if (next == socket->rx_head) break;
        socket->rx_buf[socket->rx_tail] = data[written++];
        socket->rx_tail = next;
    }
    socket->queued_total += written;
    if (written) unix_sock_wake(socket, POLLIN);
    return (int)written;
}

int unix_rx_pop(unix_sock_t *socket, uint8_t *buffer, uint32_t length) {
    uint32_t read = 0;
    while (read < length && socket->rx_head != socket->rx_tail) {
        buffer[read++] = socket->rx_buf[socket->rx_head];
        socket->rx_head = (socket->rx_head + 1) % UNIX_BUF_SZ;
    }
    socket->received_total += read;
    if (read && socket->peer) unix_sock_wake(socket->peer, POLLOUT);
    return (int)read;
}

uint32_t unix_receive_limit(const unix_sock_t *socket, uint32_t length) {
    if (!socket->passed_count) return length;
    const unix_passed_file_t *first = &socket->passed[socket->passed_head];
    if (first->message_start >= socket->received_total + length) return length;
    uint64_t limit = first->message_end - socket->received_total;
    return limit < length ? (uint32_t)limit : length;
}

int unix_passed_ready(const unix_sock_t *socket, uint64_t read_end) {
    if (!socket->passed_count) return 0;
    uint64_t start = socket->passed[socket->passed_head].message_start;
    if (start >= read_end) return 0;
    int count = 0;
    while (count < socket->passed_count &&
           socket->passed[(socket->passed_head + count) % UNIX_PASSED_FILES_MAX].message_start == start) count++;
    return count;
}

struct open_file *unix_passed_take(unix_sock_t *socket) {
    struct open_file *file = socket->passed[socket->passed_head].file;
    socket->passed_head = (socket->passed_head + 1) % UNIX_PASSED_FILES_MAX;
    socket->passed_count--;
    return file;
}

void unix_passed_discard(unix_sock_t *socket) {
    for (int count = unix_passed_ready(socket, socket->received_total); count; count--)
        open_file_release(unix_passed_take(socket));
}
