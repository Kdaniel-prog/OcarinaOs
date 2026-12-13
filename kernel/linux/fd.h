#pragma once
#include <stdint.h>
#include "../../kernel/vfs/vfs.h"
/* Open file descriptions (shared by dup/fork) and per-process descriptor tables. */

#define FD_MAX 256

struct open_file;

typedef struct file_operations {
    int64_t  (*read)(struct open_file *file, void *buffer, uint64_t count);
    int64_t  (*write)(struct open_file *file, const void *buffer, uint64_t count);
    int      (*poll)(struct open_file *file);             /* current POLLIN/POLLOUT/POLLHUP/POLLERR mask */
    uint64_t (*next_event_tick)(struct open_file *file);  /* tick when readiness may change without a notify, 0 = never */
    int64_t  (*ioctl)(struct open_file *file, uint64_t request, uint64_t argument);
    void     (*release)(struct open_file *file);
} file_operations_t;

typedef struct open_file {
    int                      reference_count;
    const file_operations_t *operations;
    uint32_t                 status_flags;   /* O_ACCMODE | O_APPEND | O_NONBLOCK | O_PATH ... */
    uint32_t                 type;           /* VFS_TYPE_* reported by fstat */
    uint64_t                 position;
    uint64_t                 directory_cursor;
    vnode_t                 *vnode;          /* VFS-backed files and directories, referenced */
    struct dentry           *dentry;         /* name the file was opened by, referenced; NULL for anonymous files */
    char                    *anonymous_name; /* /proc/self/fd text of files without a dentry ("/dmabuf:", "/memfd:x") */
    void                    *private_data;
    uint32_t                 epoll_watchers;  /* epoll interests on this file, removed at its last release */
} open_file_t;

typedef struct fd_table {
    int          reference_count;
    open_file_t *files[FD_MAX];
    uint8_t      close_on_exec[FD_MAX];
} fd_table_t;

open_file_t *open_file_create(const file_operations_t *operations, uint32_t status_flags, uint32_t type);
void         open_file_retain(open_file_t *file);
void         open_file_release(open_file_t *file);
/* New open file description on a looked-up name (takes its own references); returns 0 or a negative errno. */
int          open_file_from_dentry(struct dentry *dentry, uint32_t status_flags, open_file_t **out);
/* The same for a node without a name (dma-buf, memfd); name is what /proc/self/fd shows. */
int          open_file_from_vnode(vnode_t *vnode, const char *name, uint32_t status_flags, open_file_t **out);
/* Current absolute path of a VFS-backed file (follows renames); 0, -ENOENT without one, or -ENAMETOOLONG. */
int          open_file_path(const open_file_t *file, char *buffer, uint64_t size);

fd_table_t  *fd_table_create(void);              /* descriptors 0, 1 and 2 on the console */
fd_table_t  *fd_table_copy(fd_table_t *source);
void         fd_table_release(fd_table_t *table);
/* poll_syscalls.c: drops every epoll interest on a file that is being freed (Linux eventpoll_release). */
void         epoll_forget_file(open_file_t *file);
void         fd_table_close_on_exec(fd_table_t *table);
/* Installs file at the lowest free descriptor >= minimum_fd and takes over the caller's reference. */
int          fd_install(fd_table_t *table, open_file_t *file, int minimum_fd, int close_on_exec);
/* Installs file at exactly fd, closing what was there; takes a new reference. */
int          fd_install_at(fd_table_t *table, int fd, open_file_t *file, int close_on_exec);
open_file_t *fd_get(fd_table_t *table, int fd);
/* fd_get plus a reference, for calls that may sleep while another thread closes fd (Linux fdget). */
open_file_t *fd_get_reference(fd_table_t *table, int fd);
/* Descriptor table of the calling Linux process, NULL from kernel threads and other personalities. */
fd_table_t  *fd_table_current(void);
int          fd_close(fd_table_t *table, int fd);
/* Blocks until poll reports one of events (or an error/hangup); -EAGAIN for O_NONBLOCK, -ERESTARTSYS on a signal. */
int          file_wait_ready(open_file_t *file, int events);
/* O_NONBLOCK on the file, or MSG_DONTWAIT on the current call (Linux passes it per call, not in f_flags). */
int          file_nonblocking(const open_file_t *file);
