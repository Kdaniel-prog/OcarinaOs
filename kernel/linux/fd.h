#pragma once
#include <stdint.h>

#define FD_MAX 64

typedef enum {
    FD_NONE   = 0,
    FD_SERIAL = 1,    // serial console (stdout / stderr)
    FD_STDIN  = 2,    // stdin placeholder (reads return -EAGAIN)
    FD_VFS    = 3,    // VFS-backed file or device
} fd_type_t;

/* Forward declaration — avoids pulling all of vfs.h into fd.h */
struct vnode;

typedef struct {
    fd_type_t      type;
    uint32_t       flags;       // O_RDONLY / O_WRONLY / O_RDWR etc.
    int64_t        offset;      // current file offset (for seekable fds)
    struct vnode  *vnode;       // non-NULL for FD_VFS entries
} fd_entry_t;

typedef struct {
    fd_entry_t entries[FD_MAX];
} fd_table_t;

// Allocate a new fd table pre-populated with stdin/stdout/stderr on serial.
fd_table_t *fd_table_create(void);

// Allocate the next free fd slot (starting from 3) and assign it.
// Returns the fd number or -1 if the table is full.
int fd_alloc(fd_table_t *fdt, fd_type_t type, uint32_t flags);

// Release a file descriptor slot.
void fd_free(fd_table_t *fdt, int fd);

// Look up a descriptor.  Returns NULL if fd is out of range or unused.
fd_entry_t *fd_get(fd_table_t *fdt, int fd);
