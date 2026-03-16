#include "ipc_bridge.h"
#include "platform/serial.h"

static ipc_file_t bridge_table[IPC_BRIDGE_MAX];

void ipc_bridge_init(void) {
    for (int i = 0; i < IPC_BRIDGE_MAX; i++) bridge_table[i].in_use = 0;
    serial_puts("[IPC] Bridge initialized.\n");
}

int ipc_alloc(vnode_t *vnode, int flags) {
    for (int i = 0; i < IPC_BRIDGE_MAX; i++) {
        if (!bridge_table[i].in_use) {
            bridge_table[i].in_use = 1;
            bridge_table[i].vnode  = vnode;
            bridge_table[i].offset = 0;
            bridge_table[i].flags  = flags;
            return i;
        }
    }
    return -1;  /* ENFILE */
}

void ipc_free(int idx) {
    if (idx >= 0 && idx < IPC_BRIDGE_MAX) bridge_table[idx].in_use = 0;
}

ipc_file_t *ipc_get(int idx) {
    if (idx < 0 || idx >= IPC_BRIDGE_MAX || !bridge_table[idx].in_use)
        return NULL;
    return &bridge_table[idx];
}

/* NT HANDLE encoding: positive kernel index + 4 (to leave room for
   predefined pseudo-handles whose negative values pass through).   */
#define HANDLE_OFFSET  4

int64_t ipc_fd_to_handle(int fd) {
    if (fd < 0) return (int64_t)fd;
    return (int64_t)(fd + HANDLE_OFFSET);
}

int ipc_handle_to_fd(int64_t handle) {
    if (handle < 0) return (int)handle;     /* pseudo-handle */
    int idx = (int)handle - HANDLE_OFFSET;
    return (idx >= 0) ? idx : -1;
}
