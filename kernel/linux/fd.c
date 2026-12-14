#include "fd.h"
#include "file_lock.h"
#include "../../kernel/vfs/dentry.h"
#include "task.h"
#include "../../kernel/sched/sched.h"
#include "core/console.h"
#include "../../kernel/mm/heap.h"
#include <stddef.h>


#define CONSOLE_ROWS    25
#define CONSOLE_COLUMNS 80

open_file_t *open_file_create(const file_operations_t *operations, uint32_t status_flags, uint32_t type) {
    open_file_t *file = kmalloc(sizeof(open_file_t));
    if (!file) return NULL;
    memory_set(file, 0, sizeof(open_file_t));
    file->reference_count = 1;
    file->operations      = operations;
    file->status_flags    = status_flags;
    file->type            = type;
    return file;
}

void open_file_retain(open_file_t *file) { file->reference_count++; }

void open_file_release(open_file_t *file) {
    if (--file->reference_count > 0) return;
    file_lock_release_description_locks(file);
    if (file->epoll_interests) epoll_forget_file(file);
    if (file->operations && file->operations->release) file->operations->release(file);
    kfree(file->anonymous_name);
    kfree(file);
}

/* ── Console: stdin/stdout/stderr on the system console (kernel/core/console.c) ── */

/* End of file until the recovery console attaches the keyboard; then blocks like a terminal in raw mode. */
static int64_t console_file_read(open_file_t *file, void *buffer, uint64_t count) {
    if (!console_input_attached() || count == 0) return 0;
    while (!console_input_available()) {
        int result = file_wait_ready(file, POLLIN);
        if (result) return result;
    }
    return (int64_t)console_input_read(buffer, count);
}

static int64_t console_file_write(open_file_t *file, const void *buffer, uint64_t count) {
    (void)file;
    console_write(buffer, count);
    return (int64_t)count;
}

static int console_file_poll(open_file_t *file, poll_table_t *table) {
    (void)file;
    if (!console_input_attached()) return POLLIN | POLLOUT;
    poll_wait(table, &console_input_queue);
    return POLLOUT | (console_input_available() ? POLLIN : 0);
}

static int32_t console_foreground_group;

static int64_t console_ioctl(open_file_t *file, uint64_t request, uint64_t argument) {
    (void)file;
    switch (request) {
    case TCGETS:
        return clear_user(argument, sizeof(struct termios));
    case TCSETS: case TCSETSW: case TCSETSF:
        return 0;
    case TIOCGWINSZ: {
        struct winsize size = { .ws_row = CONSOLE_ROWS, .ws_col = CONSOLE_COLUMNS };
        return copy_to_user(argument, &size, sizeof(size));
    }
    case TIOCSWINSZ:
        return 0;
    case TIOCGPGRP:   /* no session tracking: until a shell sets one, the asking process group is in the foreground */
        return put_user(console_foreground_group ? console_foreground_group : linux_current_process()->process_group, argument);
    case TIOCSPGRP: {
        int32_t group;
        if (get_user(group, argument) < 0) return -EFAULT;
        console_foreground_group = group;
        return 0;
    }
    default:
        return -ENOTTY;
    }
}

static const file_operations_t console_operations = {
    .read = console_file_read, .write = console_file_write, .poll = console_file_poll, .ioctl = console_ioctl,
};

/* ── VFS-backed files ────────────────────────────────────────────────── */

static int64_t vnode_file_read(open_file_t *file, void *buffer, uint64_t count) {
    int64_t result = vfs_read(file->vnode, buffer, file->position, count);
    if (result > 0) file->position += (uint64_t)result;
    return result;
}

static int64_t vnode_file_write(open_file_t *file, const void *buffer, uint64_t count) {
    if (file->status_flags & O_APPEND) file->position = file->vnode->size;
    int64_t result = vfs_write(file->vnode, buffer, file->position, count);
    if (result > 0) file->position += (uint64_t)result;
    return result;
}

static int vnode_file_poll(open_file_t *file, poll_table_t *table) {
    vnode_t *vn = file->vnode;
    if (vn->ops && vn->ops->poll) return vn->ops->poll(vn, POLLIN | POLLOUT, table);
    return POLLIN | POLLOUT;
}

static int64_t vnode_file_ioctl(open_file_t *file, uint64_t request, uint64_t argument) {
    vnode_t *vn = file->vnode;
    return (vn->ops && vn->ops->ioctl) ? vn->ops->ioctl(vn, request, argument) : -ENOTTY;
}
void vnode_file_release(open_file_t *file) {
    vnode_t *vnode = file->vnode;
    if (vnode->ops && vnode->ops->close && !(file->status_flags & O_PATH)) vnode->ops->close(vnode, file);
    dentry_release(file->dentry);
    vnode_release(vnode);
}

static const file_operations_t vnode_file_operations = {
    .read = vnode_file_read, .write = vnode_file_write, .poll = vnode_file_poll,
    .ioctl = vnode_file_ioctl, .release = vnode_file_release,
};

/* New open file description on vnode; the driver's open runs here and its error goes back to the caller. */
static int open_file_attach(vnode_t *vnode, uint32_t status_flags, open_file_t **out) {
    open_file_t *file = open_file_create(&vnode_file_operations, status_flags, vnode->type);
    if (!file) return -ENOMEM;
    if (vnode->ops && vnode->ops->open && !(status_flags & O_PATH)) {   /* O_PATH opens never reach the driver */
        int result = vnode->ops->open(vnode, file);
        if (result < 0) { kfree(file); return result; }
    }
    vnode_retain(vnode);
    file->vnode = vnode;
    *out = file;
    return 0;
}

int open_file_from_dentry(dentry_t *dentry, uint32_t status_flags, open_file_t **out) {
    int result = open_file_attach(dentry->vnode, status_flags, out);
    if (result == 0) {
        dentry_retain(dentry);
        (*out)->dentry = dentry;
    }
    return result;
}

int open_file_from_vnode(vnode_t *vnode, const char *name, uint32_t status_flags, open_file_t **out) {
    char *copy = kmalloc(string_length(name) + 1);
    if (!copy) return -ENOMEM;
    string_copy(copy, name, string_length(name) + 1);
    int result = open_file_attach(vnode, status_flags, out);
    if (result < 0) kfree(copy);
    else (*out)->anonymous_name = copy;
    return result;
}

int open_file_path(const open_file_t *file, char *buffer, uint64_t size) {
    if (file->dentry) return dentry_path(file->dentry, buffer, size);
    if (!file->anonymous_name) return -ENOENT;
    if (string_length(file->anonymous_name) + 1 > size) return -ENAMETOOLONG;
    string_copy(buffer, file->anonymous_name, size);
    return 0;
}

/* ── Descriptor tables ───────────────────────────────────────────────── */

/* Every close of a descriptor drops the process's POSIX locks on that inode (Linux semantics). */
static void descriptor_release(fd_table_t *table, open_file_t *file) {
    file_lock_release_process_locks(file, table);
    open_file_release(file);
}

fd_table_t *fd_table_current(void) {
    linux_process_t *process = linux_current_process();
    return process ? process->files : NULL;
}

static fd_table_t *fd_table_allocate(void) {
    fd_table_t *table = kmalloc(sizeof(fd_table_t));
    if (!table) return NULL;
    memory_set(table, 0, sizeof(fd_table_t));
    table->reference_count = 1;
    return table;
}

fd_table_t *fd_table_create(void) {
    fd_table_t *table = fd_table_allocate();
    if (!table) return NULL;
    open_file_t *console = open_file_create(&console_operations, O_RDWR, VFS_TYPE_CHR);
    if (!console) { kfree(table); return NULL; }
    for (int fd = 0; fd < 3; fd++) { table->files[fd] = console; open_file_retain(console); }
    open_file_release(console);
    return table;
}

fd_table_t *fd_table_copy(fd_table_t *source) {
    fd_table_t *table = fd_table_allocate();
    if (!table) return NULL;
    for (int fd = 0; fd < FD_MAX; fd++) {
        table->files[fd] = source->files[fd];
        table->close_on_exec[fd] = source->close_on_exec[fd];
        if (table->files[fd]) open_file_retain(table->files[fd]);
    }
    return table;
}

void fd_table_release(fd_table_t *table) {
    if (--table->reference_count > 0) return;
    for (int fd = 0; fd < FD_MAX; fd++) if (table->files[fd]) descriptor_release(table, table->files[fd]);
    kfree(table);
}

void fd_table_close_on_exec(fd_table_t *table) {
    for (int fd = 0; fd < FD_MAX; fd++) if (table->close_on_exec[fd]) fd_close(table, fd);
}

int fd_install(fd_table_t *table, open_file_t *file, int minimum_fd, int close_on_exec) {
    for (int fd = minimum_fd < 0 ? 0 : minimum_fd; fd < FD_MAX; fd++) {
        if (table->files[fd]) continue;
        table->files[fd] = file;
        table->close_on_exec[fd] = (uint8_t)(close_on_exec != 0);
        return fd;
    }
    open_file_release(file);
    return -EMFILE;
}

int fd_install_at(fd_table_t *table, int fd, open_file_t *file, int close_on_exec) {
    if (fd < 0 || fd >= FD_MAX) return -EBADF;
    open_file_retain(file);
    open_file_t *previous = table->files[fd];
    table->files[fd] = file;
    table->close_on_exec[fd] = (uint8_t)(close_on_exec != 0);
    if (previous) descriptor_release(table, previous);
    return fd;
}

open_file_t *fd_get(fd_table_t *table, int fd) {
    if (!table || fd < 0 || fd >= FD_MAX) return NULL;
    return table->files[fd];
}

open_file_t *fd_get_reference(fd_table_t *table, int fd) {
    open_file_t *file = fd_get(table, fd);
    if (file) open_file_retain(file);
    return file;
}

int fd_close(fd_table_t *table, int fd) {
    open_file_t *file = fd_get(table, fd);
    if (!file) return -EBADF;
    table->files[fd] = NULL;
    table->close_on_exec[fd] = 0;
    descriptor_release(table, file);
    return 0;
}

int file_nonblocking(const open_file_t *file) {
    linux_thread_t *thread = linux_current_thread();
    return (file->status_flags & O_NONBLOCK) || (thread && thread->call_nonblocking);
}

int file_poll(open_file_t *file) {
    return file->operations->poll ? file->operations->poll(file, NULL) : POLLIN | POLLOUT;
}

static int poll_entry_wake(linux_wait_entry_t *wait, int events) {
    (void)events;
    poll_entry_t *entry = (poll_entry_t *)wait;
    entry->set->woken = 1;
    sched_wake(wait->thread);
    return 1;
}

static poll_entry_t *poll_entry_allocate(poll_set_t *set) {
    if (set->inline_used < POLL_SET_INLINE_ENTRIES) return &set->inline_entries[set->inline_used++];
    if (!set->chunks || set->chunks->used == POLL_CHUNK_ENTRIES) {
        poll_chunk_t *chunk = kmalloc(sizeof(poll_chunk_t));
        if (!chunk) return NULL;
        chunk->next = set->chunks;
        chunk->used = 0;
        set->chunks = chunk;
    }
    return &set->chunks->entries[set->chunks->used++];
}

static void poll_set_register(poll_table_t *table, linux_wait_queue_t *queue) {
    poll_set_t *set = (poll_set_t *)table;
    poll_entry_t *entry = poll_entry_allocate(set);
    if (!entry) { set->error = -ENOMEM; return; }
    *entry = (poll_entry_t){ .wait = { .thread = sched_current(), .wake = poll_entry_wake }, .queue = queue,
                             .file = set->registering, .set = set };
    open_file_retain(entry->file);
    linux_wait_queue_add(queue, &entry->wait);
}

void poll_set_initialize(poll_set_t *set) {
    set->table.register_queue = poll_set_register;
    set->registering = NULL;
    set->woken = set->error = 0;
    set->inline_used = 0;
    set->chunks = NULL;
}

int poll_set_file(poll_set_t *set, open_file_t *file, int register_queues) {
    if (!file->operations->poll) return POLLIN | POLLOUT;
    set->registering = file;
    return file->operations->poll(file, register_queues ? &set->table : NULL);
}

int poll_set_sleep(poll_set_t *set, uint64_t deadline_tick) {
    if (set->woken) { set->woken = 0; return WAIT_WOKEN; }
    int result = linux_sleep(deadline_tick);
    if (set->woken) { set->woken = 0; return WAIT_WOKEN; }
    return result;
}

static void poll_entry_finish(poll_entry_t *entry) {
    linux_wait_queue_remove(entry->queue, &entry->wait);
    open_file_release(entry->file);
}

void poll_set_finish(poll_set_t *set) {
    for (uint32_t index = 0; index < set->inline_used; index++) poll_entry_finish(&set->inline_entries[index]);
    while (set->chunks) {
        poll_chunk_t *chunk = set->chunks;
        for (uint32_t index = 0; index < chunk->used; index++) poll_entry_finish(&chunk->entries[index]);
        set->chunks = chunk->next;
        kfree(chunk);
    }
    set->inline_used = 0;
}

int file_wait_ready(open_file_t *file, int events) {
    poll_set_t set;
    poll_set_initialize(&set);
    int result = 0;
    for (int pass = 0; ; pass++) {
        set.woken = 0;
        if (poll_set_file(&set, file, pass == 0) & (events | POLLERR | POLLHUP)) break;
        if (file_nonblocking(file)) { result = -EAGAIN; break; }
        if (set.error) { result = set.error; break; }
        if (poll_set_sleep(&set, 0) == WAIT_INTERRUPTED) { result = -ERESTARTSYS; break; }
    }
    poll_set_finish(&set);
    return result;
}
