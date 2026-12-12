/* AF_UNIX sockets (heap-allocated) and path namespace; see docs/linux-abi.md. */
#include "unix_socket.h"
#include "platform/serial.h"
#include "fd.h"
#include "../mm/heap.h"
#include "cpu/spinlock.h"
#include <stddef.h>

static unix_sock_t *live_sockets;
static spinlock_t   live_sockets_lock = SPINLOCK_INITIALIZER;

unix_sock_t *unix_sock_alloc(void) {
    unix_sock_t *s = kmalloc(sizeof(unix_sock_t));
    uint8_t *ring = kmalloc(UNIX_BUF_SZ);
    if (!s || !ring) {
        kfree(s);
        kfree(ring);
        serial_puts("[UNIX] out of memory for a socket\n");
        return (void*)0;
    }
    uint8_t *p = (uint8_t *)s;
    for (int j = 0; j < (int)sizeof(unix_sock_t); j++) p[j] = 0;
    s->state = SOCK_ST_UNBOUND;
    s->rx_buf = ring;
    uint64_t flags = spinlock_acquire_save(&live_sockets_lock);
    s->next_socket = live_sockets;
    if (live_sockets) live_sockets->previous_socket = s;
    live_sockets = s;
    spinlock_release_restore(&live_sockets_lock, flags);
    return s;
}

void unix_sock_free(unix_sock_t *s) {
    if (!s) return;
    while (s->passed_count) {
        open_file_release(s->passed_files[s->passed_head]);
        s->passed_head = (s->passed_head + 1) % UNIX_PASSED_FILES_MAX;
        s->passed_count--;
    }
    uint64_t flags = spinlock_acquire_save(&live_sockets_lock);
    if (s->previous_socket) s->previous_socket->next_socket = s->next_socket;
    else live_sockets = s->next_socket;
    if (s->next_socket) s->next_socket->previous_socket = s->previous_socket;
    spinlock_release_restore(&live_sockets_lock, flags);
    kfree(s->rx_buf);
    kfree(s);
}

unix_sock_t *unix_sock_find(const char *path) {
    if (!path) return (void*)0;
    uint64_t flags = spinlock_acquire_save(&live_sockets_lock);
    unix_sock_t *s = live_sockets;
    for (; s; s = s->next_socket) {
        if (s->state != SOCK_ST_LISTENING) continue;
        int k = 0;
        while (s->path[k] && path[k] && s->path[k] == path[k]) k++;
        if (s->path[k] == path[k]) break;
    }
    spinlock_release_restore(&live_sockets_lock, flags);
    return s;
}
