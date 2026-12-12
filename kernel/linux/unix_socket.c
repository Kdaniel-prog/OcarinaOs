/* AF_UNIX socket pool and path namespace; see docs/linux-abi.md. */
#include "unix_socket.h"
#include "platform/serial.h"
#include "fd.h"
#include <stddef.h>

/* ── Static socket pool ──────────────────────────────────────────────────── */

static unix_sock_t g_pool[UNIX_SOCK_MAX];

unix_sock_t *unix_sock_alloc(void) {
    for (int i = 0; i < UNIX_SOCK_MAX; i++) {
        if (g_pool[i].state == SOCK_ST_FREE) {
            unix_sock_t *s = &g_pool[i];
            /* zero-init */
            uint8_t *p = (uint8_t *)s;
            for (int j = 0; j < (int)sizeof(unix_sock_t); j++) p[j] = 0;
            s->state = SOCK_ST_UNBOUND;
            return s;
        }
    }
    serial_puts("[UNIX] socket pool exhausted\n");
    return (void*)0;
}

void unix_sock_free(unix_sock_t *s) {
    if (!s) return;
    while (s->passed_count) {
        open_file_release(s->passed_files[s->passed_head]);
        s->passed_head = (s->passed_head + 1) % UNIX_PASSED_FILES_MAX;
        s->passed_count--;
    }
    if (s->bound_vnode) vfs_close(s->bound_vnode);
    s->bound_vnode = (void*)0;
    s->state = SOCK_ST_FREE;
    s->path[0] = '\0';
    s->peer = (void*)0;
}

unix_sock_t *unix_sock_find(const char *path) {
    if (!path) return (void*)0;
    for (int i = 0; i < UNIX_SOCK_MAX; i++) {
        unix_sock_t *s = &g_pool[i];
        if (s->state != SOCK_ST_LISTENING || s->bound_vnode) continue;
        /* strcmp */
        int k = 0;
        while (s->path[k] && path[k] && s->path[k] == path[k]) k++;
        if (s->path[k] == path[k]) return s;
    }
    return (void*)0;
}

unix_sock_t *unix_sock_find_bound(const struct vnode *vnode) {
    for (int index = 0; index < UNIX_SOCK_MAX; index++) {
        if (g_pool[index].state == SOCK_ST_LISTENING && g_pool[index].bound_vnode == vnode) return &g_pool[index];
    }
    return (void*)0;
}
