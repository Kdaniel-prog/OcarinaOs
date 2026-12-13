#include "fd.h"
#include "file_lock.h"
#include "../../kernel/vfs/dentry.h"
#include "task.h"
#include "platform/serial.h"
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
    if (file->epoll_watchers) epoll_forget_file(file);
    if (file->operations && file->operations->release) file->operations->release(file);
    kfree(file->anonymous_name);
    kfree(file);
}

/* ── Console: stdin/stdout/stderr on the serial port ─────────────────── */

static int64_t console_read(open_file_t *file, void *buffer, uint64_t count) {
    (void)file; (void)buffer; (void)count;
    return 0;
}

static int64_t console_write(open_file_t *file, const void *buffer, uint64_t count) {
    (void)file;
    const char *bytes = buffer;
    for (uint64_t index = 0; index < count; index++) serial_putc(bytes[index]);
    return (int64_t)count;
}

static int console_poll(open_file_t *file) { (void)file; return POLLIN | POLLOUT; }

static int32_t console_foreground_group;

static int64_t console_ioctl(open_file_t *file, uint64_t request, uint64_t argument) {
    (void)file;
    switch (request) {
    case TCGETS:
        if (!user_range_valid(argument, sizeof(struct termios))) return -EFAULT;
        memory_set((void *)argument, 0, sizeof(struct termios));
        return 0;
    case TCSETS: case TCSETSW: case TCSETSF:
        return 0;
    case TIOCGWINSZ: {
        if (!user_range_valid(argument, sizeof(struct winsize))) return -EFAULT;
        struct winsize *size = (struct winsize *)argument;
        size->ws_row = CONSOLE_ROWS; size->ws_col = CONSOLE_COLUMNS;
        size->ws_xpixel = 0; size->ws_ypixel = 0;
        return 0;
    }
    case TIOCSWINSZ:
        return 0;
    case TIOCGPGRP:
        if (!user_range_valid(argument, sizeof(int32_t))) return -EFAULT;
        *(int32_t *)argument = console_foreground_group;
        return 0;
    case TIOCSPGRP:
        if (!user_range_valid(argument, sizeof(int32_t))) return -EFAULT;
        console_foreground_group = *(int32_t *)argument;
        return 0;
    default:
        return -ENOTTY;
    }
}

static const file_operations_t console_operations = {
    .read = console_read, .write = console_write, .poll = console_poll, .ioctl = console_ioctl,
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

static int vnode_file_poll(open_file_t *file) {
    vnode_t *vn = file->vnode;
    if (vn->ops && vn->ops->poll) return vn->ops->poll(vn, POLLIN | POLLOUT);
    return POLLIN | POLLOUT;
}

static int64_t vnode_file_ioctl(open_file_t *file, uint64_t request, uint64_t argument) {
    vnode_t *vn = file->vnode;
    return (vn->ops && vn->ops->ioctl) ? vn->ops->ioctl(vn, request, argument) : -ENOTTY;
}
static void vnode_file_release(open_file_t *file) {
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

int file_wait_ready(open_file_t *file, int events) {
    for (;;) {
        int ready = file->operations->poll ? file->operations->poll(file) : events;
        if (ready & (events | POLLERR | POLLHUP)) return 0;
        if (file->status_flags & O_NONBLOCK) return -EAGAIN;
        uint64_t deadline = file->operations->next_event_tick ? file->operations->next_event_tick(file) : 0;
        if (linux_io_wait(deadline) == WAIT_INTERRUPTED) return -ERESTARTSYS;
    }
}
