#pragma once
#include <stdint.h>
#include "vfs/vfs.h"

/* Maximum simultaneous shared file objects */
#define IPC_BRIDGE_MAX  64

/* A shared file object accessible from both personalities.
   Linux addresses it by fd, Windows by HANDLE (negative pseudo-values
   map directly; positive values map through this table).            */
typedef struct {
    int         in_use;
    vnode_t    *vnode;      /* backing VFS node, referenced */
    uint64_t    offset;     /* current file position     */
    int         flags;      /* VFS_O_* open flags        */
} ipc_file_t;

void      ipc_bridge_init(void);

/* Allocate a shared file object backed by a vnode.
   Returns a positive index (used as kernel fd or mapped to HANDLE). */
int       ipc_alloc(vnode_t *vnode, int flags);
void      ipc_free(int idx);
ipc_file_t *ipc_get(int idx);

/* Translate between Linux fd and NT HANDLE.
   NT pseudo-handles (< 0) are passed through unchanged.            */
int64_t   ipc_fd_to_handle(int fd);
int       ipc_handle_to_fd(int64_t handle);
