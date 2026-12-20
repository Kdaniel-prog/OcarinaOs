#pragma once
#include <stdint.h>
#include "vfs/vfs.h"
#include "compatibility/linux/process/wait.h"
#include "lib/locks/sleep_lock.h"
/* Open file descriptions (shared by dup/fork) and per-process descriptor tables. */

#define FD_TABLE_INITIAL_CAPACITY 64        /* one bitmap word; the table doubles on demand */
#define FD_TABLE_OPEN_MAXIMUM     1048576   /* Linux fs.nr_open default: no RLIMIT_NOFILE above it */

struct open_file;
struct epoll_interest;

typedef struct file_operations {
    int64_t  (*read)(struct open_file *file, void *buffer, uint64_t count);
    int64_t  (*write)(struct open_file *file, const void *buffer, uint64_t count);
    /* Current POLLIN/POLLOUT/POLLHUP/POLLERR mask; registers the wait queues that announce changes in table. */
    int      (*poll)(struct open_file *file, poll_table_t *table);
    int64_t  (*ioctl)(struct open_file *file, uint64_t request, uint64_t argument);
    void     (*release)(struct open_file *file);
    int        lock_free;   /* read, write and poll take their own locks, not the kernel lock (docs/kernel/scheduler.md, KLOCK-1) */
    int        release_lock_free;   /* release takes its own locks: the last reference goes without the kernel lock */
    int        whole_vectors;   /* readv and writev make one read or write of all the iovecs, as Linux read_iter/write_iter */
} file_operations_t;

typedef struct open_file {
    int                      reference_count;
    int                      locks_owned;    /* atomic: set before its first flock or OFD lock; its last release drops them */
    const file_operations_t *operations;
    uint32_t                 status_flags;   /* O_ACCMODE | O_APPEND | O_NONBLOCK | O_PATH ... */
    uint32_t                 type;           /* VFS_TYPE_* reported by fstat */
    uint64_t                 position;
    uint64_t                 directory_cursor;
    sleep_lock_t             position_lock;  /* getdents, lseek and the reads and writes of self-locking files keep the position with it (Linux f_pos_lock) */
    vnode_t                 *vnode;          /* VFS-backed files and directories, referenced */
    struct dentry           *dentry;         /* name the file was opened by, referenced; NULL for anonymous files */
    char                    *anonymous_name; /* /proc/self/fd text of files without a dentry ("/dmabuf:", "/memfd:x") */
    void                    *private_data;
    struct epoll_interest   *epoll_interests; /* epoll interests watching this file, removed at its last release */
} open_file_t;

/* Growable like Linux fdtable: slots plus bitmaps in one block, see docs/kernel/linux-abi.md ("Descriptor table"). */
typedef struct fd_table {
    spinlock_t    lock;                 /* every slot and bitmap change and walk, and the growth that swaps the block */
    int           reference_count;      /* atomic; every user holds one, so the last one walks the table alone */
    int           posix_locks_used;     /* set before this table's first POSIX record lock; close then drops the table's locks on the file */
    uint32_t      capacity;             /* descriptor slots, a power of two >= FD_TABLE_INITIAL_CAPACITY */
    open_file_t **files;
    uint64_t     *open_bits;            /* bit n: descriptor n is in use */
    uint64_t     *close_on_exec_bits;
    uint64_t     *full_words;           /* bit n: open_bits[n] has no free descriptor (Linux full_fds_bits) */
} fd_table_t;

open_file_t *open_file_create(const file_operations_t *operations, uint32_t status_flags, uint32_t type);
void         open_file_retain(open_file_t *file);
void         open_file_release(open_file_t *file);
/* New open file description on a looked-up name (takes its own references); returns 0 or a negative errno. */
int          open_file_from_dentry(struct dentry *dentry, uint32_t status_flags, open_file_t **out);
/* The same for a node without a name (dma-buf, memfd); name is what /proc/self/fd shows. */
int          open_file_from_vnode(vnode_t *vnode, const char *name, uint32_t status_flags, open_file_t **out);
/* Reports mask (VFS_NOTIFY_*) on the file's vnode and, under its name, to its parent directory's watches. */
void         file_notify(open_file_t *file, uint32_t mask);
/* Release of a VFS-backed file: driver close, then its dentry and vnode references; for drivers that replace operations. */
void         vnode_file_release(open_file_t *file);
/* Current absolute path of a VFS-backed file (follows renames); 0, -ENOENT without one, or -ENAMETOOLONG. */
int          open_file_path(const open_file_t *file, char *buffer, uint64_t size);

fd_table_t  *fd_table_create(void);              /* descriptors 0, 1 and 2 on the console */
fd_table_t  *fd_table_copy(fd_table_t *source);
void         fd_table_release(fd_table_t *table);
void         fd_table_retain(fd_table_t *table);
struct linux_process;
/* A process's table with a reference (Linux get_files_struct); NULL after exit. */
fd_table_t  *fd_table_reference_of(struct linux_process *process);
/* The slot count of a process's table, 0 after exit; takes no reference, so it never closes files (/proc status). */
uint32_t     fd_table_capacity_of(struct linux_process *process);
/* The calling process's table with a reference; NULL after exit and in kernel threads. */
fd_table_t  *fd_table_current_reference(void);
/* fd_install at the lowest free descriptor of the calling process's table, held with a reference meanwhile. */
int          fd_install_current(open_file_t *file, int close_on_exec);
/* pipe2 and socketpair: both ends (references taken over) into the caller's table and their numbers to user memory;
   Linux reports EFAULT and leaves no descriptors behind. */
int64_t      fd_install_pair_current(open_file_t *ends[2], uint64_t descriptors_address, int close_on_exec);
/* poll_syscalls.c: drops every epoll interest on a file that is being freed (Linux eventpoll_release). */
void         epoll_forget_file(open_file_t *file);
void         fd_table_close_on_exec(fd_table_t *table);
/* Installs file at the lowest free descriptor >= minimum_fd and takes over the caller's reference. */
int          fd_install(fd_table_t *table, open_file_t *file, int minimum_fd, int close_on_exec);
/* Installs file at exactly fd, closing what was there; takes a new reference. */
int          fd_install_at(fd_table_t *table, int fd, open_file_t *file, int close_on_exec);
/* The file at fd with a reference (Linux fdget): the only lookup, since a close in another thread may free files without the kernel lock. */
open_file_t *fd_get_reference(fd_table_t *table, int fd);
/* The caller's fd with a reference; also takes the kernel lock (until return) for a file that is not lock-free. */
open_file_t *fd_get_call_reference(int fd);
/* The lookup alone, without taking the kernel lock (SCM_RIGHTS only queues the file). */
open_file_t *fd_get_current_reference(int fd);
int          fd_close(fd_table_t *table, int fd);
/* The lowest open descriptor >= fd, or -1, read under the table lock: walks the bitmap a word at a time. */
int          fd_next_open(fd_table_t *table, int fd);
int          fd_close_on_exec_get(fd_table_t *table, int fd);
void         fd_close_on_exec_set(fd_table_t *table, int fd, int close_on_exec);
/* RLIMIT_NOFILE soft limit of the calling process: descriptors must stay below it (Linux rlimit(RLIMIT_NOFILE)). */
uint64_t     fd_open_limit(void);
#define POLL_SET_INLINE_ENTRIES 4
#define POLL_CHUNK_ENTRIES      32

/* One entry on a polled file's wait queue; it holds a reference to that file. */
typedef struct poll_entry {
    linux_wait_entry_t  wait;
    linux_wait_queue_t *queue;
    open_file_t        *file;
    struct poll_set    *set;
} poll_entry_t;

typedef struct poll_chunk {
    struct poll_chunk *next;
    uint32_t           used;
    poll_entry_t       entries[POLL_CHUNK_ENTRIES];
} poll_chunk_t;

/* poll, select and blocking I/O: the queues the polled files registered, all waking the calling thread. */
typedef struct poll_set {
    poll_table_t  table;
    open_file_t  *registering;      /* the file whose poll operation runs now */
    int           woken;
    int           error;            /* -ENOMEM when an entry could not be allocated */
    uint32_t      inline_used;
    poll_entry_t  inline_entries[POLL_SET_INLINE_ENTRIES];
    poll_chunk_t *chunks;
} poll_set_t;

void poll_set_initialize(poll_set_t *set);
/* The file's ready mask; register = 1 on the first pass adds entries on its wait queues (Linux poll_wait). */
int  poll_set_file(poll_set_t *set, open_file_t *file, int register_queues);
/* Sleeps until a registered queue wakes, a signal or deadline_tick (0 = none); returns WAIT_*. */
int  poll_set_sleep(poll_set_t *set, uint64_t deadline_tick);
void poll_set_finish(poll_set_t *set);
/* The ready mask without registering (epoll scans, read paths). */
int  file_poll(open_file_t *file);
/* Blocks until poll reports one of events (or an error/hangup); -EAGAIN for O_NONBLOCK, -ERESTARTSYS on a signal. */
int          file_wait_ready(open_file_t *file, int events);
/* file_syscalls.c: one read or write between a user buffer and file; offset < 0 uses and advances the file position. */
int64_t      open_file_read_user(open_file_t *file, uint64_t user_buffer, uint64_t count, int64_t offset);
int64_t      open_file_write_user(open_file_t *file, uint64_t user_buffer, uint64_t count, int64_t offset);
/* Where the bytes of a transfer live: user memory, or pinned pages (io_uring registered buffers). Positions count from the start of the buffer. */
typedef struct transfer_memory {
    int   (*copy_out)(const void *context, uint64_t position, const void *source, uint64_t count);   /* kernel to memory */
    int   (*copy_in)(const void *context, uint64_t position, void *destination, uint64_t count);     /* memory to kernel */
    const void *context;
} transfer_memory_t;
int64_t      open_file_read_memory(open_file_t *file, const transfer_memory_t *memory, uint64_t count, int64_t offset);
int64_t      open_file_write_memory(open_file_t *file, const transfer_memory_t *memory, uint64_t count, int64_t offset);
typedef struct vector_request {
    uint64_t vector_address;
    uint64_t count;
    int      writing;
    int64_t  offset;              /* -1: use and advance the file position */
    uint64_t requested;           /* set by the transfer: the bytes the iovecs ask for */
} vector_request_t;
/* readv/writev/preadv/pwritev on an open file. */
int64_t      open_file_vector_transfer(open_file_t *file, vector_request_t *request);
/* fsync: commits the file's filesystem and flushes the device cache (0 for files without a vnode). */
int64_t      open_file_sync(open_file_t *file);
/* event_syscalls.c: io_uring's registered eventfd. */
int          open_file_is_eventfd(const open_file_t *file);
void         eventfd_signal(open_file_t *file);
/* pread/pwrite work on it: a VFS file that is not a FIFO or socket. */
int          open_file_seekable(const open_file_t *file);
/* O_NONBLOCK on the file, or a call that must not sleep (call_nonblocking: io_uring tries before it waits). */
int          file_nonblocking(const open_file_t *file);
