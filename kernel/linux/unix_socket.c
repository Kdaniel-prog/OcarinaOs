/* AF_UNIX sockets (heap-allocated) and path namespace; see docs/linux-abi.md. */
#include "unix_socket.h"
#include "platform/serial.h"
#include "fd.h"
#include "linux_uapi.h"
#include "../core/kernel_services.h"
#include "../mm/heap.h"
#include "cpu/spinlock.h"
#include <stddef.h>

static unix_sock_t *live_sockets;
static spinlock_t   live_sockets_lock = SPINLOCK_INITIALIZER;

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
    while (socket->passed_count) {
        open_file_release(socket->passed_files[socket->passed_head]);
        socket->passed_head = (socket->passed_head + 1) % UNIX_PASSED_FILES_MAX;
        socket->passed_count--;
    }
    uint64_t flags = spinlock_acquire_save(&live_sockets_lock);
    if (socket->previous_socket) socket->previous_socket->next_socket = socket->next_socket;
    else live_sockets = socket->next_socket;
    if (socket->next_socket) socket->next_socket->previous_socket = socket->previous_socket;
    spinlock_release_restore(&live_sockets_lock, flags);
    kfree(socket->rx_buf);
    kfree(socket);
}

unix_sock_t *unix_sock_find(const char *path) {
    if (!path) return (void*)0;
    uint64_t flags = spinlock_acquire_save(&live_sockets_lock);
    unix_sock_t *socket = live_sockets;
    for (; socket; socket = socket->next_socket) {
        if (socket->state != SOCK_ST_LISTENING) continue;
        int character = 0;
        while (socket->path[character] && path[character] && socket->path[character] == path[character]) character++;
        if (socket->path[character] == path[character]) break;
    }
    spinlock_release_restore(&live_sockets_lock, flags);
    return socket;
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
    if (written) unix_sock_wake(socket, POLLIN);
    return (int)written;
}

int unix_rx_pop(unix_sock_t *socket, uint8_t *buffer, uint32_t length) {
    uint32_t read = 0;
    while (read < length && socket->rx_head != socket->rx_tail) {
        buffer[read++] = socket->rx_buf[socket->rx_head];
        socket->rx_head = (socket->rx_head + 1) % UNIX_BUF_SZ;
    }
    if (read && socket->peer) unix_sock_wake(socket->peer, POLLOUT);
    return (int)read;
}
