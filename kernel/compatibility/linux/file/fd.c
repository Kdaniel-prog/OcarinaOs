#include "fd.h"
#include "compatibility/linux/file/access/file_lock.h"
#include "vfs/cache/dentry.h"
#include "vfs/notify.h"
#include "vfs/vfs_lock.h"
#include "compatibility/linux/process/task.h"
#include "sched/sched.h"
#include "sched/kernel_lock.h"
#include "core/log/console.h"
#include "mm/heap/heap.h"
#include "mm/virtual/user_memory.h"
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

void open_file_retain(open_file_t *file) { __atomic_add_fetch(&file->reference_count, 1, __ATOMIC_RELAXED); }

/* Drops a reference unless it is the last (Linux refcount_dec_and_lock): the last one goes under the kernel lock. */
static int reference_drop_unless_last(int *reference_count) {
    int count = __atomic_load_n(reference_count, __ATOMIC_RELAXED);
    while (count > 1)
        if (__atomic_compare_exchange_n(reference_count, &count, count - 1, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) return 1;
    return 0;
}

/* File locks and epoll interests have their own locks; the release operation chooses whether the kernel lock is needed. */
static void open_file_destroy(open_file_t *file) {
    file_lock_release_description_locks(file);
    if (__atomic_load_n(&file->epoll_interests, __ATOMIC_ACQUIRE)) epoll_forget_file(file);
    if (file->operations && file->operations->release) file->operations->release(file);
    kfree(file->anonymous_name);
    kfree(file);
}

/* Every lookup holds a reference (fd_get_reference), so nothing finds a file whose count reached 0 (docs/kernel/scheduler.md). */
void open_file_release(open_file_t *file) {
    if (file->operations && file->operations->release_lock_free) {
        if (__atomic_sub_fetch(&file->reference_count, 1, __ATOMIC_ACQ_REL) == 0) open_file_destroy(file);
        return;
    }
    if (reference_drop_unless_last(&file->reference_count)) return;
    kernel_lock_acquire();
    if (__atomic_sub_fetch(&file->reference_count, 1, __ATOMIC_ACQ_REL) == 0) open_file_destroy(file);
    kernel_lock_release();
}

/* ── Console: stdin/stdout/stderr on the system console (kernel/core/log/console.c) ── */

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

/* Linux fsnotify for an open file: its dentry names it for the watches of the parent directory. */
void file_notify(open_file_t *file, uint32_t mask) {
    if (file->dentry) vfs_notify_dentry(file->dentry, mask);
    else if (file->vnode) vfs_notify_vnode(file->vnode, mask);
}

static int64_t vnode_file_read(open_file_t *file, void *buffer, uint64_t count) {
    int64_t result = vfs_read(file->vnode, buffer, file->position, count);
    if (result > 0) { file->position += (uint64_t)result; file_notify(file, VFS_NOTIFY_ACCESS); }
    return result;
}

static int64_t vnode_file_write(open_file_t *file, const void *buffer, uint64_t count) {
    if (file->status_flags & O_APPEND) file->position = file->vnode->size;
    int64_t result = vfs_write(file->vnode, buffer, file->position, count);
    if (result > 0) { file->position += (uint64_t)result; file_notify(file, VFS_NOTIFY_MODIFY); }
    return result;
}

/* Files of a lock_free filesystem: the VFS lock keeps the shared position and the data in step (Linux f_pos_lock). */
static int64_t locked_vnode_file_read(open_file_t *file, void *buffer, uint64_t count) {
    vfs_lock_acquire();
    int64_t result = vnode_file_read(file, buffer, count);
    vfs_lock_release();
    return result;
}

static int64_t locked_vnode_file_write(open_file_t *file, const void *buffer, uint64_t count) {
    vfs_lock_acquire();
    int64_t result = vnode_file_write(file, buffer, count);
    vfs_lock_release();
    return result;
}

/* Files of a filesystem that locks itself: the position lock keeps the shared position in step (Linux f_pos_lock). */
static int64_t positioned_vnode_file_read(open_file_t *file, void *buffer, uint64_t count) {
    sleep_lock_acquire(&file->position_lock);
    int64_t result = vnode_file_read(file, buffer, count);
    sleep_lock_release(&file->position_lock);
    return result;
}

static int64_t positioned_vnode_file_write(open_file_t *file, const void *buffer, uint64_t count) {
    sleep_lock_acquire(&file->position_lock);
    int64_t result = vnode_file_write(file, buffer, count);
    sleep_lock_release(&file->position_lock);
    return result;
}

static int vnode_file_poll(open_file_t *file, poll_table_t *table) {
    vnode_t *vn = file->vnode;
    if (!vn->ops || !vn->ops->poll) return POLLIN | POLLOUT;
    int kernel = vfs_operation_begin(vn);
    int result = vn->ops->poll(vn, POLLIN | POLLOUT, table);
    vfs_operation_end(kernel);
    return result;
}

static int64_t vnode_file_ioctl(open_file_t *file, uint64_t request, uint64_t argument) {
    vnode_t *vn = file->vnode;
    return (vn->ops && vn->ops->ioctl) ? vn->ops->ioctl(vn, request, argument) : -ENOTTY;
}

/* The driver's close runs under its operation lock, like its open (a lock_free driver's release holds no kernel lock). */
static void vnode_file_close(vnode_t *vnode, open_file_t *file) {
    int kernel = vfs_operation_begin(vnode);
    vnode->ops->close(vnode, file);
    vfs_operation_end(kernel);
}

void vnode_file_release(open_file_t *file) {
    vnode_t *vnode = file->vnode;
    if (vnode->ops && vnode->ops->close && !(file->status_flags & O_PATH)) vnode_file_close(vnode, file);
    if (!(file->status_flags & O_PATH)) file_notify(file, (file->status_flags & O_ACCMODE) == O_RDONLY ? VFS_NOTIFY_CLOSE_NOWRITE : VFS_NOTIFY_CLOSE_WRITE);
    dentry_release(file->dentry);
    vnode_release(vnode);
}

static const file_operations_t vnode_file_operations = {
    .read = vnode_file_read, .write = vnode_file_write, .poll = vnode_file_poll,
    .ioctl = vnode_file_ioctl, .release = vnode_file_release,
};

static const file_operations_t lock_free_vnode_file_operations = {
    .read = locked_vnode_file_read, .write = locked_vnode_file_write, .poll = vnode_file_poll,
    .ioctl = vnode_file_ioctl, .release = vnode_file_release, .lock_free = 1, .release_lock_free = 1,
};

static const file_operations_t self_locking_vnode_file_operations = {
    .read = positioned_vnode_file_read, .write = positioned_vnode_file_write, .poll = vnode_file_poll,
    .ioctl = vnode_file_ioctl, .release = vnode_file_release, .lock_free = 1, .release_lock_free = 1,
};

static const file_operations_t *vnode_file_operations_for(const vnode_t *vnode) {
    if (vnode->ops && vnode->ops->locks_itself) return &self_locking_vnode_file_operations;
    return vnode->ops && vnode->ops->lock_free ? &lock_free_vnode_file_operations : &vnode_file_operations;
}

/* New open file description on vnode; the driver's open runs here and its error goes back to the caller. */
static int open_file_attach(vnode_t *vnode, uint32_t status_flags, open_file_t **out) {
    open_file_t *file = open_file_create(vnode_file_operations_for(vnode), status_flags, vnode->type);
    if (!file) return -ENOMEM;
    if (vnode->ops && vnode->ops->open && !(status_flags & O_PATH)) {   /* O_PATH opens never reach the driver */
        int kernel = vfs_operation_begin(vnode);
        int result = vnode->ops->open(vnode, file);
        vfs_operation_end(kernel);
        if (result < 0) { kfree(file); return result; }
    }
    file->status_flags &= ~(uint32_t)O_NOCTTY;   /* only the open itself looks at it (Linux do_dentry_open) */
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
        if (!(status_flags & O_PATH)) vfs_notify_dentry(dentry, VFS_NOTIFY_OPEN);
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

#define BITS_PER_WORD 64

/* Every close drops the process's POSIX locks on that inode; the fence pairs with F_SETLK's check that fd is open. */
static void descriptor_release(fd_table_t *table, open_file_t *file) {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (__atomic_load_n(&table->posix_locks_used, __ATOMIC_SEQ_CST)) file_lock_release_process_locks(file, table);
    open_file_release(file);
}

fd_table_t *fd_table_reference_of(linux_process_t *process) {
    uint64_t flags = spinlock_acquire_save(&process->files_lock);
    fd_table_t *table = process->files;
    if (table) __atomic_add_fetch(&table->reference_count, 1, __ATOMIC_RELAXED);
    spinlock_release_restore(&process->files_lock, flags);
    return table;
}

uint32_t fd_table_capacity_of(linux_process_t *process) {
    uint64_t flags = spinlock_acquire_save(&process->files_lock);
    uint32_t capacity = process->files ? __atomic_load_n(&process->files->capacity, __ATOMIC_RELAXED) : 0;
    spinlock_release_restore(&process->files_lock, flags);
    return capacity;
}

fd_table_t *fd_table_current_reference(void) {
    linux_process_t *process = linux_current_process();
    return process ? fd_table_reference_of(process) : NULL;
}

int fd_install_current(open_file_t *file, int close_on_exec) {
    fd_table_t *table = fd_table_current_reference();
    if (!table) {   /* the process is exiting */
        open_file_release(file);
        return -EBADF;
    }
    int fd = fd_install(table, file, 0, close_on_exec);
    fd_table_release(table);
    return fd;
}

void fd_table_retain(fd_table_t *table) { __atomic_add_fetch(&table->reference_count, 1, __ATOMIC_RELAXED); }

uint64_t fd_open_limit(void) {
    linux_process_t *process = linux_current_process();
    return process ? process->resource_limits[RLIMIT_NOFILE].rlim_cur : FD_TABLE_OPEN_MAXIMUM;
}

static uint32_t words_for(uint32_t bits) { return (bits + BITS_PER_WORD - 1) / BITS_PER_WORD; }

/* Slots and the three bitmaps share one zeroed block, so growing is one allocation and one free. */
static int storage_allocate(fd_table_t *table, uint32_t capacity) {
    uint32_t words = words_for(capacity), full_words = words_for(words);
    uint64_t bytes = (uint64_t)capacity * sizeof(open_file_t *) + (2ULL * words + full_words) * sizeof(uint64_t);
    uint8_t *block = kmalloc(bytes);
    if (!block) return -ENOMEM;
    memory_set(block, 0, bytes);
    table->capacity           = capacity;
    table->files              = (open_file_t **)block;
    table->open_bits          = (uint64_t *)(block + (uint64_t)capacity * sizeof(open_file_t *));
    table->close_on_exec_bits = table->open_bits + words;
    table->full_words         = table->close_on_exec_bits + words;
    return 0;
}

static void slot_mark(fd_table_t *table, int fd, int in_use) {
    uint32_t word = (uint32_t)fd / BITS_PER_WORD;
    uint64_t bit = 1ULL << (fd % BITS_PER_WORD);
    if (in_use) table->open_bits[word] |= bit; else table->open_bits[word] &= ~bit;
    uint64_t full_bit = 1ULL << (word % BITS_PER_WORD);
    if (table->open_bits[word] == ~0ULL) table->full_words[word / BITS_PER_WORD] |= full_bit;
    else table->full_words[word / BITS_PER_WORD] &= ~full_bit;
}

static void close_on_exec_store(fd_table_t *table, int fd, int close_on_exec) {
    uint64_t bit = 1ULL << (fd % BITS_PER_WORD);
    if (close_on_exec) table->close_on_exec_bits[fd / BITS_PER_WORD] |= bit;
    else table->close_on_exec_bits[fd / BITS_PER_WORD] &= ~bit;
}

/* Slot changes run under the table lock (docs/kernel/scheduler.md, "Files without the kernel lock"). */
static void slot_fill(fd_table_t *table, int fd, open_file_t *file, int close_on_exec) {
    __atomic_store_n(&table->files[fd], file, __ATOMIC_RELEASE);
    slot_mark(table, fd, 1);
    close_on_exec_store(table, fd, close_on_exec);
}

static void slot_clear(fd_table_t *table, int fd) {
    __atomic_store_n(&table->files[fd], NULL, __ATOMIC_RELEASE);
    slot_mark(table, fd, 0);
    close_on_exec_store(table, fd, 0);
}

static uint32_t capacity_for(uint64_t descriptors) {
    uint32_t capacity = FD_TABLE_INITIAL_CAPACITY;
    while (capacity < descriptors) capacity *= 2;
    return capacity;
}

static int next_open(const fd_table_t *table, int fd);
static int close_on_exec_bit(const fd_table_t *table, int fd);

/* Moves every open descriptor into a new block under the table lock, which every reader of the block holds. */
static int table_resize(fd_table_t *table, uint32_t capacity) {
    fd_table_t resized = { 0 };
    if (storage_allocate(&resized, capacity) < 0) return -ENOMEM;
    uint64_t flags = spinlock_acquire_save(&table->lock);
    if (capacity <= table->capacity) {
        spinlock_release_restore(&table->lock, flags);
        kfree(resized.files);
        return 0;
    }
    for (int fd = next_open(table, 0); fd >= 0; fd = next_open(table, fd + 1))
        slot_fill(&resized, fd, table->files[fd], close_on_exec_bit(table, fd));
    open_file_t **previous = table->files;
    table->capacity           = resized.capacity;
    table->files              = resized.files;
    table->open_bits          = resized.open_bits;
    table->close_on_exec_bits = resized.close_on_exec_bits;
    table->full_words         = resized.full_words;
    spinlock_release_restore(&table->lock, flags);
    kfree(previous);
    return 0;
}

/* Linux expand_files: doubles until fd fits; callers have checked fd against RLIMIT_NOFILE (<= nr_open). */
static int table_reserve(fd_table_t *table, uint64_t fd) {
    uint32_t current = __atomic_load_n(&table->capacity, __ATOMIC_ACQUIRE);
    if (fd < current) return 0;
    uint32_t capacity = capacity_for(fd + 1);
    return table_resize(table, capacity < current * 2 ? current * 2 : capacity);
}

/* The bitmap walks below run under the table lock, or on a table nobody else references any more. */
static int next_open(const fd_table_t *table, int fd) {
    if (fd < 0) fd = 0;
    for (uint32_t word = (uint32_t)fd / BITS_PER_WORD; word < words_for(table->capacity); word++) {
        uint64_t bits = table->open_bits[word];
        if (word == (uint32_t)fd / BITS_PER_WORD) bits &= ~0ULL << (fd % BITS_PER_WORD);
        if (bits) return (int)(word * BITS_PER_WORD + (uint32_t)__builtin_ctzll(bits));
    }
    return -1;
}

int fd_next_open(fd_table_t *table, int fd) {
    uint64_t flags = spinlock_acquire_save(&table->lock);
    int next = next_open(table, fd);
    spinlock_release_restore(&table->lock, flags);
    return next;
}

/* Lowest free descriptor >= minimum (Linux find_next_fd): full_words skips 64 full bitmap words per test. */
static uint64_t next_free(const fd_table_t *table, uint64_t minimum) {
    uint32_t words = words_for(table->capacity), word = (uint32_t)(minimum / BITS_PER_WORD);
    if (word >= words) return minimum;
    uint64_t free_bits = ~table->open_bits[word] & (~0ULL << (minimum % BITS_PER_WORD));
    if (free_bits) return (uint64_t)word * BITS_PER_WORD + (uint32_t)__builtin_ctzll(free_bits);
    for (word++; word < words; ) {
        uint64_t not_full = ~table->full_words[word / BITS_PER_WORD] & (~0ULL << (word % BITS_PER_WORD));
        if (!not_full) { word = (word / BITS_PER_WORD + 1) * BITS_PER_WORD; continue; }
        word = word / BITS_PER_WORD * BITS_PER_WORD + (uint32_t)__builtin_ctzll(not_full);
        if (word >= words) break;
        return (uint64_t)word * BITS_PER_WORD + (uint32_t)__builtin_ctzll(~table->open_bits[word]);
    }
    return table->capacity;
}

static int close_on_exec_bit(const fd_table_t *table, int fd) {
    return (table->close_on_exec_bits[fd / BITS_PER_WORD] >> (fd % BITS_PER_WORD)) & 1;
}

int fd_close_on_exec_get(fd_table_t *table, int fd) {
    uint64_t flags = spinlock_acquire_save(&table->lock);
    int close_on_exec = fd >= 0 && (uint32_t)fd < table->capacity && table->files[fd] && close_on_exec_bit(table, fd);
    spinlock_release_restore(&table->lock, flags);
    return close_on_exec;
}

void fd_close_on_exec_set(fd_table_t *table, int fd, int close_on_exec) {
    uint64_t flags = spinlock_acquire_save(&table->lock);
    if (fd >= 0 && (uint32_t)fd < table->capacity && table->files[fd]) close_on_exec_store(table, fd, close_on_exec);
    spinlock_release_restore(&table->lock, flags);
}

static fd_table_t *fd_table_allocate(uint32_t capacity) {
    fd_table_t *table = kmalloc(sizeof(fd_table_t));
    if (!table) return NULL;
    table->lock            = (spinlock_t)SPINLOCK_INITIALIZER;
    table->reference_count = 1;
    table->posix_locks_used = 0;
    if (storage_allocate(table, capacity) < 0) { kfree(table); return NULL; }
    return table;
}

fd_table_t *fd_table_create(void) {
    fd_table_t *table = fd_table_allocate(FD_TABLE_INITIAL_CAPACITY);
    if (!table) return NULL;
    open_file_t *console = open_file_create(&console_operations, O_RDWR, VFS_TYPE_CHR);
    if (!console) { fd_table_release(table); return NULL; }
    for (int fd = 0; fd < 3; fd++) { slot_fill(table, fd, console, 0); open_file_retain(console); }
    open_file_release(console);
    return table;
}

static int highest_open(const fd_table_t *table) {
    int highest = -1;
    for (int fd = next_open(table, 0); fd >= 0; fd = next_open(table, fd + 1)) highest = fd;
    return highest;
}

static int highest_open_locked(fd_table_t *table) {
    uint64_t flags = spinlock_acquire_save(&table->lock);
    int highest = highest_open(table);
    spinlock_release_restore(&table->lock, flags);
    return highest;
}

/* The copy is sized for the highest open descriptor, so a table that once grew large shrinks on fork. */
fd_table_t *fd_table_copy(fd_table_t *source) {
    for (;;) {
        fd_table_t *table = fd_table_allocate(capacity_for((uint64_t)highest_open_locked(source) + 1));
        if (!table) return NULL;
        uint64_t flags = spinlock_acquire_save(&source->lock);
        int fits = highest_open(source) < (int)table->capacity;
        for (int fd = fits ? next_open(source, 0) : -1; fd >= 0; fd = next_open(source, fd + 1)) {
            slot_fill(table, fd, source->files[fd], close_on_exec_bit(source, fd));
            open_file_retain(source->files[fd]);
        }
        spinlock_release_restore(&source->lock, flags);
        if (fits) return table;
        fd_table_release(table);
    }
}

/* Every user holds a reference (fd_table_reference_of), so the last one walks the table alone. */
void fd_table_release(fd_table_t *table) {
    if (__atomic_sub_fetch(&table->reference_count, 1, __ATOMIC_ACQ_REL)) return;
    for (int fd = next_open(table, 0); fd >= 0; fd = next_open(table, fd + 1))
        descriptor_release(table, table->files[fd]);
    kfree(table->files);
    kfree(table);
}

/* The next open descriptor >= *fd marked close-on-exec leaves the table in the same hold of its lock (Linux do_close_on_exec). */
static open_file_t *close_on_exec_take(fd_table_t *table, int *fd) {
    uint64_t flags = spinlock_acquire_save(&table->lock);
    int found = next_open(table, *fd);
    while (found >= 0 && !close_on_exec_bit(table, found)) found = next_open(table, found + 1);
    open_file_t *file = found >= 0 ? table->files[found] : NULL;
    if (file) slot_clear(table, found);
    spinlock_release_restore(&table->lock, flags);
    *fd = found + 1;
    return file;
}

void fd_table_close_on_exec(fd_table_t *table) {
    int fd = 0;
    for (open_file_t *file; (file = close_on_exec_take(table, &fd)); ) descriptor_release(table, file);
}

/* The free slot is found and filled under the table lock; growing the table drops it and looks again. */
int fd_install(fd_table_t *table, open_file_t *file, int minimum_fd, int close_on_exec) {
    uint64_t minimum = minimum_fd < 0 ? 0 : (uint64_t)minimum_fd, limit = fd_open_limit();
    for (;;) {
        uint64_t flags = spinlock_acquire_save(&table->lock);
        uint64_t fd = next_free(table, minimum);
        if (fd < limit && fd < table->capacity) {
            slot_fill(table, (int)fd, file, close_on_exec != 0);
            spinlock_release_restore(&table->lock, flags);
            return (int)fd;
        }
        spinlock_release_restore(&table->lock, flags);
        int error = fd >= limit ? -EMFILE : table_reserve(table, fd);
        if (error < 0) {
            open_file_release(file);
            return error;
        }
    }
}

static int64_t pair_install(fd_table_t *table, open_file_t *ends[2], uint64_t descriptors_address, int close_on_exec) {
    int first_fd = fd_install(table, ends[0], 0, close_on_exec);
    if (first_fd < 0) { open_file_release(ends[1]); return first_fd; }
    int second_fd = fd_install(table, ends[1], 0, close_on_exec);
    if (second_fd < 0) { fd_close(table, first_fd); return second_fd; }
    int32_t descriptors[2] = { first_fd, second_fd };
    if (copy_to_user(descriptors_address, descriptors, sizeof(descriptors)) == 0) return 0;
    fd_close(table, first_fd);
    fd_close(table, second_fd);
    return -EFAULT;
}

int64_t fd_install_pair_current(open_file_t *ends[2], uint64_t descriptors_address, int close_on_exec) {
    fd_table_t *table = fd_table_current_reference();
    if (!table) {
        open_file_release(ends[0]);
        open_file_release(ends[1]);
        return -EBADF;
    }
    int64_t result = pair_install(table, ends, descriptors_address, close_on_exec);
    fd_table_release(table);
    return result;
}

int fd_install_at(fd_table_t *table, int fd, open_file_t *file, int close_on_exec) {
    if (fd < 0 || (uint64_t)fd >= fd_open_limit()) return -EBADF;
    if (table_reserve(table, (uint64_t)fd) < 0) return -ENOMEM;
    open_file_retain(file);
    uint64_t flags = spinlock_acquire_save(&table->lock);
    open_file_t *previous = table->files[fd];
    slot_fill(table, fd, file, close_on_exec != 0);
    spinlock_release_restore(&table->lock, flags);
    if (previous) descriptor_release(table, previous);
    return fd;
}

open_file_t *fd_get_reference(fd_table_t *table, int fd) {
    if (!table || fd < 0) return NULL;
    uint64_t flags = spinlock_acquire_save(&table->lock);
    open_file_t *file = (uint32_t)fd < table->capacity ? table->files[fd] : NULL;
    if (file) open_file_retain(file);
    spinlock_release_restore(&table->lock, flags);
    return file;
}

open_file_t *fd_get_current_reference(int fd) {
    linux_process_t *process = linux_current_process();
    uint64_t flags = spinlock_acquire_save(&process->files_lock);
    open_file_t *file = fd_get_reference(process->files, fd);
    spinlock_release_restore(&process->files_lock, flags);
    return file;
}

open_file_t *fd_get_call_reference(int fd) {
    open_file_t *file = fd_get_current_reference(fd);
    if (file && !file->operations->lock_free) kernel_lock_acquire();
    return file;
}

int fd_close(fd_table_t *table, int fd) {
    if (!table || fd < 0) return -EBADF;
    uint64_t flags = spinlock_acquire_save(&table->lock);
    open_file_t *file = (uint32_t)fd < table->capacity ? table->files[fd] : NULL;
    if (file) slot_clear(table, fd);
    spinlock_release_restore(&table->lock, flags);
    if (!file) return -EBADF;
    descriptor_release(table, file);
    return 0;
}

int open_file_seekable(const open_file_t *file) {
    return file->vnode && file->vnode->type != VFS_TYPE_FIFO && file->vnode->type != VFS_TYPE_SOCK;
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
    __atomic_store_n(&entry->set->woken, 1, __ATOMIC_RELEASE);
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

static int poll_set_take_wake(poll_set_t *set) { return __atomic_exchange_n(&set->woken, 0, __ATOMIC_ACQ_REL); }

int poll_set_sleep(poll_set_t *set, uint64_t deadline_tick) {
    if (poll_set_take_wake(set)) return WAIT_WOKEN;
    int result = linux_sleep(deadline_tick);
    return poll_set_take_wake(set) ? WAIT_WOKEN : result;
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
