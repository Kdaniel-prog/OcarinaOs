#include "compatibility/linux/process/task.h"
#include "compatibility/linux/file/pipe/pipe.h"
#include "compatibility/linux/file/access/file_lock.h"
#include "compatibility/linux/file/access/file_permissions.h"
#include "vfs/cache/dentry.h"
#include "vfs/notify.h"
#include "vfs/vfs_lock.h"
#include "sched/kernel_lock.h"
#include "mm/heap/heap.h"
#include "sched/kernel_lock.h"
#include <stddef.h>

#define ANONYMOUS_FILE_PERMISSIONS    0600
#define ACCESS_MODE_MASK              7     /* R_OK | W_OK | X_OK, the same bits as VFS_MAY_* */
#define BLOCK_SIZE                    4096
#define STAT_BLOCK_SIZE               512
#define IOV_MAX                       1024
#define RESOLVE_FLAGS_EMPTY           0
#define TRANSFER_CHUNK_MAX            (64 * 1024)   /* bounds the kernel copy of one read or write; larger requests loop */
#define SMALL_TRANSFER_MAX            256           /* tiny transfers (eventfd, single bytes) use the stack, not the heap */
#define MAX_RW_COUNT                  0x7FFFF000ULL /* Linux caps one transfer at INT_MAX rounded down to a page */

/* A referenced descriptor for calls that only use its vnode, whose operations lock themselves (vfs_operation_begin). */
static open_file_t *current_file(int64_t fd) { return fd_get_current_reference((int)fd); }
/* Keeps the file alive if another thread closes fd during a sleep (docs/kernel/scheduler.md, "Files without the kernel lock"). */
static open_file_t *current_file_reference(int64_t fd) { return fd_get_call_reference((int)fd); }

/* ── read / write ────────────────────────────────────────────────────── */

/* Files and drivers only see kernel buffers: data moves through a bounce buffer and the copy helpers. */
static int file_read_allowed(const open_file_t *file) {
    if ((file->status_flags & O_ACCMODE) == O_WRONLY || (file->status_flags & O_PATH)) return -EBADF;
    return file->operations->read ? 0 : -EINVAL;
}

static int file_write_allowed(const open_file_t *file) {
    if ((file->status_flags & O_ACCMODE) == O_RDONLY || (file->status_flags & O_PATH)) return -EBADF;
    return file->operations->write ? 0 : -EINVAL;
}

/* Regular files and disks fill a whole request; pipes, sockets and devices may return less, so one chunk is enough. */
static int file_repeats_transfer(const open_file_t *file) {
    return file->type == VFS_TYPE_REG || file->type == VFS_TYPE_BLK;
}

static uint8_t *bounce_allocate(uint64_t count, uint8_t *small_buffer, uint64_t *capacity) {
    *capacity = count < TRANSFER_CHUNK_MAX ? count : TRANSFER_CHUNK_MAX;
    return *capacity <= SMALL_TRANSFER_MAX ? small_buffer : kmalloc(*capacity);
}

static void bounce_free(uint8_t *bounce, const uint8_t *small_buffer) {
    if (bounce != small_buffer) kfree(bounce);
}

/* One chunk at the call's own offset (pread family, *offset advances) or at the shared file position (*offset < 0). */
static int64_t chunk_read(open_file_t *file, uint8_t *bounce, uint64_t chunk, int64_t *offset) {
    if (*offset < 0) return file->operations->read(file, bounce, chunk);
    int64_t result = vfs_read(file->vnode, bounce, (uint64_t)*offset, chunk);
    if (result > 0) { *offset += result; file_notify(file, VFS_NOTIFY_ACCESS); }
    return result;
}

static int64_t chunk_write(open_file_t *file, const uint8_t *bounce, uint64_t chunk, int64_t *offset) {
    if (*offset < 0) return file->operations->write(file, bounce, chunk);
    if (file->status_flags & O_APPEND) *offset = (int64_t)file->vnode->size;   /* Linux pwrite appends on O_APPEND */
    int64_t result = vfs_write(file->vnode, bounce, (uint64_t)*offset, chunk);
    if (result > 0) { *offset += result; file_notify(file, VFS_NOTIFY_MODIFY); }
    return result;
}

/* RLIMIT_FSIZE: a write that starts at or beyond the limit raises SIGXFSZ and fails; one that crosses it is cut short (Linux generic_write_check_limits). */
static int fsize_limit_exceeded(void) {
    signal_information_t information = { .code = SI_KERNEL };
    signal_send_thread(linux_current_thread(), SIGXFSZ, &information);
    return -EFBIG;
}

static uint64_t fsize_limit(void) { return linux_current_process()->resource_limits[RLIMIT_FSIZE].rlim_cur; }

static int64_t write_limit_apply(const open_file_t *file, int64_t offset, uint64_t *count) {
    uint64_t limit = fsize_limit();
    if (file->type != VFS_TYPE_REG || limit == RLIM_INFINITY) return 0;
    uint64_t position = (file->status_flags & O_APPEND) ? file->vnode->size : offset >= 0 ? (uint64_t)offset : file->position;
    if (position >= limit) return fsize_limit_exceeded();
    if (*count > limit - position) *count = limit - position;
    return 0;
}

/* Gives bytes back to the shared position under the VFS lock, where lock-free files move it (filesystems.md, "Locking"). */
static void position_rewind(open_file_t *file, uint64_t length) {
    vfs_lock_acquire();
    file->position -= length;
    vfs_lock_release();
}

/* offset < 0 uses and advances the shared file position; otherwise the position never moves (Linux pread). */
int64_t open_file_read_memory(open_file_t *file, const transfer_memory_t *memory, uint64_t count, int64_t offset) {
    int allowed = file_read_allowed(file);
    if (allowed < 0) return allowed;
    uint8_t small_buffer[SMALL_TRANSFER_MAX];
    uint64_t capacity;
    uint8_t *bounce = bounce_allocate(count, small_buffer, &capacity);
    if (!bounce) return -ENOMEM;
    int64_t total = 0;
    do {
        uint64_t chunk = count - (uint64_t)total < capacity ? count - (uint64_t)total : capacity;
        int64_t result = chunk_read(file, bounce, chunk, &offset);
        if (result < 0) { if (!total) total = result; break; }
        if (memory->copy_out(memory->context, (uint64_t)total, bounce, (uint64_t)result) < 0) {
            if (offset < 0 && file_repeats_transfer(file)) position_rewind(file, (uint64_t)result);   /* undelivered bytes stay unread */
            if (!total) total = -EFAULT;
            break;
        }
        total += result;
        if ((uint64_t)result < chunk || !file_repeats_transfer(file)) break;
    } while ((uint64_t)total < count);
    bounce_free(bounce, small_buffer);
    return total;
}

int64_t open_file_write_memory(open_file_t *file, const transfer_memory_t *memory, uint64_t count, int64_t offset) {
    int allowed = file_write_allowed(file);
    if (allowed < 0) return allowed;
    if (count) {
        int64_t limited = write_limit_apply(file, offset, &count);
        if (limited < 0) return limited;
    }
    uint8_t small_buffer[SMALL_TRANSFER_MAX];
    uint64_t capacity;
    uint8_t *bounce = bounce_allocate(count, small_buffer, &capacity);
    if (!bounce) return -ENOMEM;
    int64_t total = 0;
    do {
        uint64_t chunk = count - (uint64_t)total < capacity ? count - (uint64_t)total : capacity;
        if (memory->copy_in(memory->context, (uint64_t)total, bounce, chunk) < 0) { if (!total) total = -EFAULT; break; }
        int64_t result = chunk_write(file, bounce, chunk, &offset);
        if (result < 0) { if (!total) total = result; break; }
        total += result;
        if ((uint64_t)result < chunk) break;
    } while ((uint64_t)total < count);
    bounce_free(bounce, small_buffer);
    return total;
}

static int user_copy_out(const void *context, uint64_t position, const void *source, uint64_t count) {
    return copy_to_user(*(const uint64_t *)context + position, source, count);
}

static int user_copy_in(const void *context, uint64_t position, void *destination, uint64_t count) {
    return copy_from_user(destination, *(const uint64_t *)context + position, count);
}

int64_t open_file_read_user(open_file_t *file, uint64_t user_buffer, uint64_t count, int64_t offset) {
    int allowed = file_read_allowed(file);
    if (allowed < 0) return allowed;
    if (count > MAX_RW_COUNT) count = MAX_RW_COUNT;
    if (count && !user_range_valid(user_buffer, count)) return -EFAULT;
    return open_file_read_memory(file, &(transfer_memory_t){ user_copy_out, user_copy_in, &user_buffer }, count, offset);
}

int64_t open_file_write_user(open_file_t *file, uint64_t user_buffer, uint64_t count, int64_t offset) {
    int allowed = file_write_allowed(file);
    if (allowed < 0) return allowed;
    if (count > MAX_RW_COUNT) count = MAX_RW_COUNT;
    if (count && !user_range_valid(user_buffer, count)) return -EFAULT;
    return open_file_write_memory(file, &(transfer_memory_t){ user_copy_out, user_copy_in, &user_buffer }, count, offset);
}

/* A file reference is held for the whole call, so a close in another thread cannot free it (Linux fdget). */
static int64_t sys_read(int64_t fd, uint64_t buffer, uint64_t count) {
    open_file_t *file = current_file_reference(fd);
    if (!file) return -EBADF;
    int64_t result = open_file_read_user(file, buffer, count, -1);
    open_file_release(file);
    return result;
}

static int64_t sys_write(int64_t fd, uint64_t buffer, uint64_t count) {
    open_file_t *file = current_file_reference(fd);
    if (!file) return -EBADF;
    int64_t result = open_file_write_user(file, buffer, count, -1);
    open_file_release(file);
    return result;
}

/* Copies and checks the whole iovec array before any transfer, as Linux's import_iovec does. */
static int64_t vector_import(uint64_t vector_address, uint64_t count, struct iovec *vector) {
    if (copy_from_user(vector, vector_address, count * sizeof(struct iovec)) < 0) return -EFAULT;
    uint64_t total = 0;
    for (uint64_t index = 0; index < count; index++) {
        if ((int64_t)vector[index].iov_len < 0) return -EINVAL;
        if (vector[index].iov_len && !user_range_valid(vector[index].iov_base, vector[index].iov_len)) return -EFAULT;
        if (vector[index].iov_len > MAX_RW_COUNT - total) vector[index].iov_len = MAX_RW_COUNT - total;
        total += vector[index].iov_len;
    }
    return 0;
}

/* The iovecs of one readv or writev as transfer memory, so a whole_vectors file sees them as one buffer. */
typedef struct {
    const struct iovec *vector;
    uint64_t            count;
} vector_memory_t;

typedef struct {
    void    *kernel;
    uint64_t count;
    int      to_user;   /* the direction */
} vector_copy_t;

/* Walks to the segment holding position, then copies segment by segment. */
static int vector_memory_copy(const vector_memory_t *memory, uint64_t position, vector_copy_t copy) {
    uint8_t *bytes = copy.kernel;
    uint64_t count = copy.count;
    for (uint64_t index = 0; index < memory->count && count; index++) {
        uint64_t length = memory->vector[index].iov_len;
        if (position >= length) { position -= length; continue; }
        uint64_t chunk = length - position < count ? length - position : count;
        uint64_t user = memory->vector[index].iov_base + position;
        if ((copy.to_user ? copy_to_user(user, bytes, chunk) : copy_from_user(bytes, user, chunk)) < 0) return -EFAULT;
        bytes += chunk;
        count -= chunk;
        position = 0;
    }
    return count ? -EFAULT : 0;
}

static int vector_copy_out(const void *context, uint64_t position, const void *source, uint64_t count) {
    return vector_memory_copy(context, position, (vector_copy_t){ (void *)source, count, 1 });
}

static int vector_copy_in(const void *context, uint64_t position, void *destination, uint64_t count) {
    return vector_memory_copy(context, position, (vector_copy_t){ destination, count, 0 });
}

static int64_t vector_transfer_whole(open_file_t *file, vector_request_t *request, const struct iovec *vector) {
    vector_memory_t vectors = { vector, request->count };
    transfer_memory_t memory = { vector_copy_out, vector_copy_in, &vectors };
    return request->writing ? open_file_write_memory(file, &memory, request->requested, request->offset)
                            : open_file_read_memory(file, &memory, request->requested, request->offset);
}

int64_t open_file_vector_transfer(open_file_t *file, vector_request_t *request) {
    int allowed = request->writing ? file_write_allowed(file) : file_read_allowed(file);
    if (allowed < 0) return allowed;
    if (request->count > IOV_MAX) return -EINVAL;
    if (!request->count) return 0;
    if (request->offset >= 0 && !open_file_seekable(file)) return -ESPIPE;
    struct iovec *vector = kmalloc(request->count * sizeof(struct iovec));
    if (!vector) return -ENOMEM;
    int64_t total = vector_import(request->vector_address, request->count, vector);
    request->requested = 0;
    for (uint64_t index = 0; total >= 0 && index < request->count; index++) request->requested += vector[index].iov_len;
    if (total >= 0 && file->operations && file->operations->whole_vectors) {
        total = vector_transfer_whole(file, request, vector);
        kfree(vector);
        return total;
    }
    for (uint64_t index = 0; total >= 0 && index < request->count; index++) {
        if (!vector[index].iov_len) continue;
        int64_t offset = request->offset < 0 ? -1 : request->offset + total;
        int64_t result = request->writing ? open_file_write_user(file, vector[index].iov_base, vector[index].iov_len, offset)
                                          : open_file_read_user(file, vector[index].iov_base, vector[index].iov_len, offset);
        if (result < 0) { if (!total) total = result; break; }
        total += result;
        if ((uint64_t)result < vector[index].iov_len) break;
    }
    kfree(vector);
    return total;
}

static int64_t vector_transfer(int64_t fd, vector_request_t *request) {
    open_file_t *file = current_file_reference(fd);
    if (!file) return -EBADF;
    int64_t result = open_file_vector_transfer(file, request);
    open_file_release(file);
    return result;
}

static int64_t sys_readv(int64_t fd, uint64_t vector, uint64_t count) {
    return vector_transfer(fd, &(vector_request_t){ .vector_address = vector, .count = count, .writing = 0, .offset = -1 });
}
static int64_t sys_writev(int64_t fd, uint64_t vector, uint64_t count) {
    return vector_transfer(fd, &(vector_request_t){ .vector_address = vector, .count = count, .writing = 1, .offset = -1 });
}
static int64_t sys_preadv(int64_t fd, uint64_t vector, uint64_t count, int64_t offset) {
    return offset < 0 ? -EINVAL : vector_transfer(fd, &(vector_request_t){ .vector_address = vector, .count = count, .writing = 0, .offset = offset });
}
static int64_t sys_pwritev(int64_t fd, uint64_t vector, uint64_t count, int64_t offset) {
    return offset < 0 ? -EINVAL : vector_transfer(fd, &(vector_request_t){ .vector_address = vector, .count = count, .writing = 1, .offset = offset });
}

static int64_t positional_transfer(int64_t fd, const struct iovec *segment, int64_t offset, int writing) {
    if (offset < 0) return -EINVAL;
    open_file_t *file = current_file_reference(fd);
    if (!file) return -EBADF;
    int64_t result = !open_file_seekable(file) ? -ESPIPE
                   : writing ? open_file_write_user(file, segment->iov_base, segment->iov_len, offset)
                             : open_file_read_user(file, segment->iov_base, segment->iov_len, offset);
    open_file_release(file);
    return result;
}

static int64_t sys_pread64(int64_t fd, uint64_t buffer, uint64_t count, int64_t offset) {
    return positional_transfer(fd, &(struct iovec){ .iov_base = buffer, .iov_len = count }, offset, 0);
}
static int64_t sys_pwrite64(int64_t fd, uint64_t buffer, uint64_t count, int64_t offset) {
    return positional_transfer(fd, &(struct iovec){ .iov_base = buffer, .iov_len = count }, offset, 1);
}

static int64_t position_set(open_file_t *file, int64_t offset, uint64_t whence) {
    int64_t base;
    switch (whence) {
    case SEEK_SET: base = 0; break;
    case SEEK_CUR: base = (int64_t)file->position; break;
    case SEEK_END: base = (int64_t)file->vnode->size; break;
    default: return -EINVAL;
    }
    if (base + offset < 0) return -EINVAL;
    file->position = (uint64_t)(base + offset);
    if (file->type == VFS_TYPE_DIR && file->position == 0) file->directory_cursor = 0;
    return (int64_t)file->position;
}

/* The position moves under both locks that reads and writes keep it with: the position lock (filesystems that lock
   themselves, getdents64's cursor) and the VFS lock (ramfs); other files hold the kernel lock as well. */
static int64_t sys_lseek(int64_t fd, int64_t offset, uint64_t whence) {
    open_file_t *file = current_file_reference(fd);
    if (!file) return -EBADF;
    int64_t result = -ESPIPE;
    if (file->vnode) {
        sleep_lock_acquire(&file->position_lock);
        vfs_lock_acquire();
        result = position_set(file, offset, whence);
        vfs_lock_release();
        sleep_lock_release(&file->position_lock);
    }
    open_file_release(file);
    return result;
}

/* ── open / close ────────────────────────────────────────────────────── */

/* Linux build_open_flags: the access mode, plus write for O_TRUNC; a file the call created is not checked. */
static int open_access_mask(uint32_t access, uint64_t flags) {
    int mask = access == O_RDONLY ? VFS_MAY_READ : access == O_WRONLY ? VFS_MAY_WRITE : VFS_MAY_READ | VFS_MAY_WRITE;
    return flags & O_TRUNC ? mask | VFS_MAY_WRITE : mask;
}

static int64_t sys_openat(int64_t dirfd, uint64_t path_address, uint64_t flags, uint64_t mode) {
    char path[VFS_PATH_MAX];
    int result = linux_resolve_path((int)dirfd, path_address, path);
    if (result < 0) return result;
    linux_process_t *process = linux_current_process();
    dentry_t *dentry = NULL;
    int created = 0;
    result = vfs_lookup_dentry(path, !(flags & O_NOFOLLOW), &dentry);
    if (result == 0 && (flags & O_CREAT) && (flags & O_EXCL)) result = -EEXIST;
    else if (result == -ENOENT && (flags & O_CREAT)) {
        result = vfs_create(path, VFS_TYPE_REG | ((uint32_t)mode & 07777 & ~process->umask), &dentry);
        created = result == 0;
        if (created) flags &= ~(uint64_t)O_TRUNC;
    }
    if (result < 0) { if (result == -EEXIST) dentry_release(dentry); return result; }
    vnode_t *vn = dentry->vnode;
    uint32_t access = (uint32_t)flags & O_ACCMODE;
    if (vn->type == VFS_TYPE_LNK && !(flags & O_PATH)) result = -ELOOP;
    else if ((flags & O_DIRECTORY) && vn->type != VFS_TYPE_DIR) result = -ENOTDIR;
    else if (vn->type == VFS_TYPE_DIR && access != O_RDONLY) result = -EISDIR;
    else if (!(flags & O_PATH) && !created) result = vfs_permission(vn, open_access_mask(access, flags));
    if (result == 0 && (flags & O_TRUNC) && vn->type == VFS_TYPE_REG && access != O_RDONLY) result = vfs_truncate(vn, 0);
    open_file_t *file = NULL;
    uint32_t status = (uint32_t)flags & (O_ACCMODE | O_APPEND | O_NONBLOCK | O_PATH | O_DIRECTORY | O_NOCTTY);
    if (result == 0) result = open_file_from_dentry(dentry, status, &file);
    dentry_release(dentry);
    if (result < 0) return result;
    return fd_install_current(file, (flags & O_CLOEXEC) != 0);
}

static int64_t sys_open(uint64_t path, uint64_t flags, uint64_t mode) { return sys_openat(AT_FDCWD, path, flags, mode); }
static int64_t sys_creat(uint64_t path, uint64_t mode) {
    return sys_openat(AT_FDCWD, path, O_CREAT | O_WRONLY | O_TRUNC, mode);
}

/* close and dup run without the kernel lock: the table is referenced, a closed file's teardown takes the lock. */
static int64_t sys_close(int64_t fd) {
    fd_table_t *table = fd_table_current_reference();
    int64_t result = fd_close(table, (int)fd);
    if (table) fd_table_release(table);
    return result;
}

/* The process's reference and the caller's own: more means another process shares the table. */
#define FILES_UNSHARED_REFERENCES 2

/* Another thread of the process may have unshared first: then its table stays and the copy goes. */
static void files_replace(fd_table_t *shared, fd_table_t *copy) {
    linux_process_t *process = linux_current_process();
    uint64_t flags = spinlock_acquire_save(&process->files_lock);
    int replaced = process->files == shared;
    if (replaced) process->files = copy;
    spinlock_release_restore(&process->files_lock, flags);
    fd_table_release(replaced ? shared : copy);
}

/* CLOSE_RANGE_UNSHARE and unshare(CLONE_FILES): a table shared with another process (CLONE_FILES) becomes a private copy. */
int linux_files_unshare(void) {
    fd_table_t *shared = fd_table_current_reference();
    if (!shared) return 0;
    int result = 0;
    if (__atomic_load_n(&shared->reference_count, __ATOMIC_ACQUIRE) > FILES_UNSHARED_REFERENCES) {
        fd_table_t *copy = fd_table_copy(shared);
        if (copy) files_replace(shared, copy);
        else result = -ENOMEM;
    }
    fd_table_release(shared);
    return result;
}

/* Each step finds the next descriptor under the table lock, so the table may grow or shrink meanwhile. */
static int64_t sys_close_range(uint64_t first, uint64_t last, uint64_t flags) {
    if (first > last || (flags & ~(uint64_t)(CLOSE_RANGE_UNSHARE | CLOSE_RANGE_CLOEXEC))) return -EINVAL;
    if ((flags & CLOSE_RANGE_UNSHARE) && linux_files_unshare() < 0) return -ENOMEM;
    if (first > INT32_MAX) return 0;
    fd_table_t *table = fd_table_current_reference();
    if (!table) return 0;
    for (int fd = fd_next_open(table, (int)first); fd >= 0 && (uint64_t)fd <= last; fd = fd_next_open(table, fd + 1)) {
        if (flags & CLOSE_RANGE_CLOEXEC) fd_close_on_exec_set(table, fd, 1);
        else fd_close(table, fd);
    }
    fd_table_release(table);
    return 0;
}

/* ── dup / fcntl / ioctl ─────────────────────────────────────────────── */

static int64_t sys_dup(int64_t fd) {
    fd_table_t *table = fd_table_current_reference();
    open_file_t *file = fd_get_reference(table, (int)fd);
    int64_t result = file ? fd_install(table, file, 0, 0) : -EBADF;
    if (table) fd_table_release(table);
    return result;
}

static int64_t sys_dup3(int64_t old_fd, int64_t new_fd, uint64_t flags) {
    if (flags & ~(uint64_t)O_CLOEXEC) return -EINVAL;
    if (old_fd == new_fd) return -EINVAL;
    fd_table_t *table = fd_table_current_reference();
    open_file_t *file = fd_get_reference(table, (int)old_fd);
    int64_t result = file ? fd_install_at(table, (int)new_fd, file, (flags & O_CLOEXEC) != 0) : -EBADF;
    if (file) open_file_release(file);
    if (table) fd_table_release(table);
    return result;
}

static int64_t sys_dup2(int64_t old_fd, int64_t new_fd) {
    if (old_fd != new_fd) return sys_dup3(old_fd, new_fd, 0);
    open_file_t *file = fd_get_current_reference((int)old_fd);
    if (!file) return -EBADF;
    open_file_release(file);
    return new_fd;
}

/* A descriptor and its table, both held by references: another thread may close it or unshare the table. */
typedef struct descriptor_reference {
    fd_table_t  *table;
    open_file_t *file;
    int          fd;
} descriptor_reference_t;

static int descriptor_reference_take(int64_t fd, descriptor_reference_t *descriptor) {
    descriptor->table = fd_table_current_reference();
    descriptor->file = fd_get_reference(descriptor->table, (int)fd);
    descriptor->fd = (int)fd;
    if (descriptor->file) return 0;
    if (descriptor->table) fd_table_release(descriptor->table);
    return -EBADF;
}

static void descriptor_reference_drop(descriptor_reference_t *descriptor) {
    open_file_release(descriptor->file);
    fd_table_release(descriptor->table);
}

static int64_t file_control(const descriptor_reference_t *descriptor, uint64_t command, uint64_t argument) {
    fd_table_t *table = descriptor->table;
    open_file_t *file = descriptor->file;
    int fd = descriptor->fd;
    switch (command) {
    case F_DUPFD:
    case F_DUPFD_CLOEXEC:
        if (argument >= fd_open_limit()) return -EINVAL;
        open_file_retain(file);
        return fd_install(table, file, (int)argument, command == F_DUPFD_CLOEXEC);
    case F_GETFD: return fd_close_on_exec_get(table, fd) ? FD_CLOEXEC : 0;
    case F_SETFD: fd_close_on_exec_set(table, fd, (argument & FD_CLOEXEC) != 0); return 0;
    case F_GETFL: return file->status_flags;
    case F_SETFL: {   /* a lock-free FIONBIO may change the same word meanwhile */
        uint32_t old = __atomic_load_n(&file->status_flags, __ATOMIC_RELAXED), wanted;
        do wanted = (old & ~(uint32_t)(O_APPEND | O_NONBLOCK)) | ((uint32_t)argument & (O_APPEND | O_NONBLOCK));
        while (!__atomic_compare_exchange_n(&file->status_flags, &old, wanted, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED));
        return 0;
    }
    case F_GETLK: case F_SETLK: case F_SETLKW:
    case F_OFD_GETLK: case F_OFD_SETLK: case F_OFD_SETLKW:
        return file_lock_fcntl(file, &(record_lock_call_t){ fd, (int)command, argument });
    case F_ADD_SEALS: return memfd_add_seals(file, (uint32_t)argument);
    case F_GET_SEALS: return memfd_get_seals(file);
    default:
        return -EINVAL;
    }
}

static int64_t sys_fcntl(int64_t fd, uint64_t command, uint64_t argument) {
    descriptor_reference_t descriptor;
    if (descriptor_reference_take(fd, &descriptor) < 0) return -EBADF;
    int64_t result = file_control(&descriptor, command, argument);
    descriptor_reference_drop(&descriptor);
    return result;
}

static int64_t file_ioctl(const descriptor_reference_t *descriptor, uint64_t request, uint64_t argument) {
    open_file_t *file = descriptor->file;
    int32_t nonblocking;
    switch (request) {
    case FIOCLEX:  fd_close_on_exec_set(descriptor->table, descriptor->fd, 1); return 0;
    case FIONCLEX: fd_close_on_exec_set(descriptor->table, descriptor->fd, 0); return 0;
    case FIONBIO:
        if (get_user(nonblocking, argument) < 0) return -EFAULT;
        if (nonblocking) __atomic_fetch_or(&file->status_flags, O_NONBLOCK, __ATOMIC_RELAXED);
        else __atomic_fetch_and(&file->status_flags, ~(uint32_t)O_NONBLOCK, __ATOMIC_RELAXED);
        return 0;
    default:
        return file->operations->ioctl ? file->operations->ioctl(file, request, argument) : -ENOTTY;
    }
}

/* A file that is not lock_free runs its ioctl under the kernel lock, like its read and write. */
static int64_t sys_ioctl(int64_t fd, uint64_t request, uint64_t argument) {
    descriptor_reference_t descriptor;
    if (descriptor_reference_take(fd, &descriptor) < 0) return -EBADF;
    int kernel_lock_needed = !descriptor.file->operations->lock_free;
    if (kernel_lock_needed) kernel_lock_acquire();
    int64_t result = file_ioctl(&descriptor, request, argument);
    if (kernel_lock_needed) kernel_lock_release();
    descriptor_reference_drop(&descriptor);
    return result;
}

static int64_t sys_pipe2(uint64_t fds_address, uint64_t flags) {
    if (flags & ~(uint64_t)(O_CLOEXEC | O_NONBLOCK)) return -EINVAL;
    open_file_t *ends[2];
    if (pipe_create(&ends[0], &ends[1]) < 0) return -ENOMEM;
    ends[0]->status_flags |= (uint32_t)flags & O_NONBLOCK;
    ends[1]->status_flags |= (uint32_t)flags & O_NONBLOCK;
    return fd_install_pair_current(ends, fds_address, (flags & O_CLOEXEC) != 0);
}

static int64_t sys_pipe(uint64_t fds_address) { return sys_pipe2(fds_address, 0); }

/* ── sendfile, copy_file_range ───────────────────────────────────────── */

/* One transfer between two files through a kernel buffer; a negative offset uses and advances the file position. */
typedef struct copy_request {
    open_file_t *input, *output;
    int64_t      input_offset, output_offset;
    uint64_t     count;
} copy_request_t;

/* The bytes of a short write go back to the input, so the next call sends them again (Linux splice). */
static void input_rewind(open_file_t *input, int64_t *offset, uint64_t length) {
    if (*offset >= 0) *offset -= (int64_t)length;
    else if (open_file_seekable(input)) position_rewind(input, length);
}

static int64_t file_copy(copy_request_t *request) {
    uint64_t capacity;
    uint8_t small_buffer[SMALL_TRANSFER_MAX];
    uint8_t *bounce = bounce_allocate(request->count, small_buffer, &capacity);
    if (!bounce) return -ENOMEM;
    int64_t total = 0;
    while ((uint64_t)total < request->count) {
        uint64_t chunk = request->count - (uint64_t)total < capacity ? request->count - (uint64_t)total : capacity;
        int64_t read = chunk_read(request->input, bounce, chunk, &request->input_offset);
        if (read <= 0) { if (!total) total = read; break; }
        int64_t written = 0;
        while (written < read) {
            int64_t result = chunk_write(request->output, bounce + written, (uint64_t)(read - written), &request->output_offset);
            if (result <= 0) { if (!total && !written) total = result ? result : -EIO; break; }
            written += result;
            if (request->output->type != VFS_TYPE_REG) break;
        }
        total += written;
        if (written < read) { input_rewind(request->input, &request->input_offset, (uint64_t)(read - written)); break; }
    }
    bounce_free(bounce, small_buffer);
    return total;
}

/* The offset the caller keeps in user memory: read before the transfer, written back after it. */
static int offset_load(uint64_t address, int64_t *offset) {
    *offset = -1;
    if (!address) return 0;
    if (get_user(*offset, address) < 0) return -EFAULT;
    return *offset < 0 ? -EINVAL : 0;
}

static int64_t offset_store(uint64_t address, int64_t offset, int64_t result) {
    if (address && result >= 0 && put_user(offset, address) < 0) return -EFAULT;
    return result;
}

static int64_t sys_sendfile(int64_t output_fd, int64_t input_fd, uint64_t offset_address, uint64_t count) {
    open_file_t *input = current_file_reference(input_fd);
    open_file_t *output = current_file_reference(output_fd);
    int64_t result = !input || !output ? -EBADF : 0;
    copy_request_t request = { .input = input, .output = output, .count = count < MAX_RW_COUNT ? count : MAX_RW_COUNT };
    if (result == 0) result = file_read_allowed(input) < 0 || file_write_allowed(output) < 0 ? -EBADF : 0;
    if (result == 0 && input->type != VFS_TYPE_REG && input->type != VFS_TYPE_BLK) result = -EINVAL;
    if (result == 0) result = offset_load(offset_address, &request.input_offset);
    request.output_offset = -1;
    if (result == 0) result = file_copy(&request);
    if (result >= 0) result = offset_store(offset_address, request.input_offset, result);
    if (input) open_file_release(input);
    if (output) open_file_release(output);
    return result;
}

static int copy_range_overlaps(const copy_request_t *request) {
    if (request->input->vnode != request->output->vnode) return 0;
    uint64_t input_start = request->input_offset < 0 ? request->input->position : (uint64_t)request->input_offset;
    uint64_t output_start = request->output_offset < 0 ? request->output->position : (uint64_t)request->output_offset;
    return input_start < output_start + request->count && output_start < input_start + request->count;
}

static int64_t copy_range_validate(const copy_request_t *request, uint64_t flags) {
    if (flags) return -EINVAL;
    if (file_read_allowed(request->input) < 0 || file_write_allowed(request->output) < 0) return -EBADF;
    if (request->output->status_flags & O_APPEND) return -EBADF;
    if (request->input->type != VFS_TYPE_REG || request->output->type != VFS_TYPE_REG) return -EINVAL;
    return copy_range_overlaps(request) ? -EINVAL : 0;
}

typedef struct copy_range_arguments {
    int64_t  input_fd, output_fd;
    uint64_t input_offset_address, output_offset_address;
} copy_range_arguments_t;

static int64_t copy_range_run(const copy_range_arguments_t *arguments, uint64_t count, uint64_t flags) {
    open_file_t *input = current_file_reference(arguments->input_fd);
    open_file_t *output = current_file_reference(arguments->output_fd);
    copy_request_t request = { .input = input, .output = output, .count = count < MAX_RW_COUNT ? count : MAX_RW_COUNT };
    int64_t result = !input || !output ? -EBADF : 0;
    if (result == 0) result = offset_load(arguments->input_offset_address, &request.input_offset);
    if (result == 0) result = offset_load(arguments->output_offset_address, &request.output_offset);
    if (result == 0) result = copy_range_validate(&request, flags);
    if (result == 0) result = file_copy(&request);
    if (result >= 0) result = offset_store(arguments->input_offset_address, request.input_offset, result);
    if (result >= 0) result = offset_store(arguments->output_offset_address, request.output_offset, result);
    if (input) open_file_release(input);
    if (output) open_file_release(output);
    return result;
}

static int64_t sys_copy_file_range(int64_t input_fd, uint64_t input_offset, int64_t output_fd, uint64_t output_offset,
                                   uint64_t count, uint64_t flags) {
    return copy_range_run(&(copy_range_arguments_t){ input_fd, output_fd, input_offset, output_offset }, count, flags);
}

/* ── stat family ─────────────────────────────────────────────────────── */

static void fill_stat_from_vnode(struct stat *status, const vnode_t *vn) {
    int kernel = vfs_operation_begin(vn);
    memory_set(status, 0, sizeof(*status));
    status->st_dev     = vfs_device_number(vn);
    status->st_rdev    = vn->represented_device;
    status->st_ino     = vn->inode_number ? vn->inode_number : (uint64_t)vn;
    status->st_nlink   = vn->link_count;   /* 0 for unlinked and anonymous files, as on Linux */
    status->st_mode    = vfs_vnode_mode(vn);
    status->st_uid     = vn->uid;
    status->st_gid     = vn->gid;
    status->st_size    = (int64_t)vn->size;
    status->st_blksize = BLOCK_SIZE;
    status->st_blocks  = (int64_t)((vn->size + STAT_BLOCK_SIZE - 1) / STAT_BLOCK_SIZE);
    status->st_atime   = status->st_mtime = status->st_ctime = (uint64_t)vn->modification_time;
    vfs_operation_end(kernel);
}

static void fill_stat_from_file(struct stat *status, const open_file_t *file) {
    if (file->vnode) { fill_stat_from_vnode(status, file->vnode); return; }
    memory_set(status, 0, sizeof(*status));
    status->st_ino     = (uint64_t)file;
    status->st_nlink   = 1;
    status->st_mode    = file->type | ANONYMOUS_FILE_PERMISSIONS;
    status->st_blksize = BLOCK_SIZE;
}

/* dirfd + path of the *at calls to a referenced vnode (*out may be NULL for AT_EMPTY_PATH on a vnode-less fd); *file is referenced too. */
static int lookup_at(int64_t dirfd, uint64_t path_address, uint64_t flags, vnode_t **out, open_file_t **file) {
    *file = NULL;
    char first_character;
    if ((flags & AT_EMPTY_PATH) && get_user(first_character, path_address) == 0 && first_character == '\0') {
        *file = current_file(dirfd);
        if (!*file) return -EBADF;
        *out = (*file)->vnode;
        if (*out) vnode_retain(*out);
        return 0;
    }
    char path[VFS_PATH_MAX];
    int result = linux_resolve_path((int)dirfd, path_address, path);
    if (result < 0) return result;
    return (flags & AT_SYMLINK_NOFOLLOW) ? vfs_lookup_no_follow(path, out) : vfs_lookup(path, out);
}

static int64_t sys_newfstatat(int64_t dirfd, uint64_t path, uint64_t status_address, uint64_t flags) {
    vnode_t *vn;
    open_file_t *file;
    int result = lookup_at(dirfd, path, flags, &vn, &file);
    if (result < 0) return result;
    struct stat status;
    if (file) fill_stat_from_file(&status, file);
    else fill_stat_from_vnode(&status, vn);
    vnode_release(vn);
    if (file) open_file_release(file);
    return copy_to_user(status_address, &status, sizeof(status));
}

static int64_t sys_stat(uint64_t path, uint64_t status)  { return sys_newfstatat(AT_FDCWD, path, status, 0); }
static int64_t sys_lstat(uint64_t path, uint64_t status) { return sys_newfstatat(AT_FDCWD, path, status, AT_SYMLINK_NOFOLLOW); }
static int64_t sys_fstat(int64_t fd, uint64_t status_address) {
    open_file_t *file = current_file_reference(fd);
    if (!file) return -EBADF;
    struct stat status;
    fill_stat_from_file(&status, file);
    open_file_release(file);
    return copy_to_user(status_address, &status, sizeof(status));
}

static int64_t sys_statx(int64_t dirfd, uint64_t path, uint64_t flags, uint64_t mask, uint64_t statx_address) {
    (void)mask;
    vnode_t *vn;
    open_file_t *file;
    int result = lookup_at(dirfd, path, flags, &vn, &file);
    if (result < 0) return result;
    struct stat status;
    if (file) fill_stat_from_file(&status, file);
    else fill_stat_from_vnode(&status, vn);
    vnode_release(vn);
    if (file) open_file_release(file);
    struct statx extended_status;
    struct statx *extended = &extended_status;
    memory_set(extended, 0, sizeof(*extended));
    extended->stx_mask      = STATX_BASIC_STATS;
    extended->stx_blksize   = (uint32_t)status.st_blksize;
    extended->stx_nlink     = (uint32_t)status.st_nlink;
    extended->stx_uid       = status.st_uid;
    extended->stx_gid       = status.st_gid;
    extended->stx_mode      = (uint16_t)status.st_mode;
    extended->stx_ino       = status.st_ino;
    extended->stx_size      = (uint64_t)status.st_size;
    extended->stx_blocks    = (uint64_t)status.st_blocks;
    extended->stx_atime.tv_sec = extended->stx_mtime.tv_sec = extended->stx_ctime.tv_sec = (int64_t)status.st_mtime;
    extended->stx_dev_minor = (uint32_t)status.st_dev;
    extended->stx_rdev_major = vfs_device_major((uint32_t)status.st_rdev);
    extended->stx_rdev_minor = vfs_device_minor((uint32_t)status.st_rdev);
    return copy_to_user(statx_address, extended, sizeof(*extended));
}

/* Without AT_EACCESS the walk and the check use the real IDs, as Linux do_faccessat does. */
static int64_t sys_faccessat2(int64_t dirfd, uint64_t path, uint64_t mode, uint64_t flags) {
    if (mode & ~(uint64_t)ACCESS_MODE_MASK) return -EINVAL;
    if (flags & ~(uint64_t)(AT_EACCESS | AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH)) return -EINVAL;
    credentials_t *saved = NULL;
    int result = flags & AT_EACCESS ? 0 : linux_access_credentials_begin(&saved);
    if (result < 0) return result;
    vnode_t *vn = NULL;
    open_file_t *file;
    result = lookup_at(dirfd, path, flags, &vn, &file);
    if (result == 0 && vn && mode) result = vfs_permission(vn, (int)mode);
    if (vn) vnode_release(vn);
    if (file) open_file_release(file);
    if (saved) linux_access_credentials_end(saved);
    return result;
}

static int64_t sys_faccessat(int64_t dirfd, uint64_t path, uint64_t mode) { return sys_faccessat2(dirfd, path, mode, 0); }
static int64_t sys_access(uint64_t path, uint64_t mode) { return sys_faccessat2(AT_FDCWD, path, mode, 0); }

/* ── Directories ─────────────────────────────────────────────────────── */

typedef struct directory_record_buffer {
    vfs_directory_entry_t entry;
    uint8_t               record[sizeof(struct linux_dirent64) + VFS_NAME_MAX + 1 + sizeof(uint64_t)] __attribute__((aligned(8)));
} directory_record_buffer_t;

/* Records are copied out one at a time under the position lock (Linux f_pos_lock); a fault after the first returns the bytes so far. */
static int64_t directory_records_copy(open_file_t *file, uint64_t buffer, uint64_t count) {
    directory_record_buffer_t *scratch = kmalloc(sizeof(directory_record_buffer_t));
    if (!scratch) return -ENOMEM;
    sleep_lock_acquire(&file->position_lock);
    uint64_t used = 0;
    int64_t result = 0;
    for (;;) {
        uint64_t cursor = file->directory_cursor;
        int status = vfs_readdir(file->vnode, &cursor, &scratch->entry);
        if (status < 0) { result = status; break; }
        if (status == 0) break;
        uint64_t name_length = string_length(scratch->entry.name);
        uint64_t record_length = CMSG_ALIGN(sizeof(struct linux_dirent64) + name_length + 1);
        if (used + record_length > count) {
            if (!used) result = -EINVAL;
            break;
        }
        memory_set(scratch->record, 0, record_length);
        struct linux_dirent64 *record = (struct linux_dirent64 *)scratch->record;
        record->d_ino    = scratch->entry.inode_number ? scratch->entry.inode_number : 1;
        record->d_off    = (int64_t)cursor;
        record->d_reclen = (uint16_t)record_length;
        record->d_type   = (uint8_t)(scratch->entry.type >> 12);
        memory_copy(record->d_name, scratch->entry.name, name_length + 1);
        if (copy_to_user(buffer + used, scratch->record, record_length) < 0) {
            if (!used) result = -EFAULT;
            break;
        }
        used += record_length;
        file->directory_cursor = cursor;
    }
    sleep_lock_release(&file->position_lock);
    kfree(scratch);
    return result < 0 ? result : (int64_t)used;
}

static int64_t sys_getdents64(int64_t fd, uint64_t buffer, uint64_t count) {
    open_file_t *file = current_file(fd);
    if (!file) return -EBADF;
    int64_t result = file->vnode && file->type == VFS_TYPE_DIR ? directory_records_copy(file, buffer, count) : -ENOTDIR;
    open_file_release(file);
    return result;
}

/* Another thread's chdir changes the name under the VFS lock, so it is copied out under that lock first. */
static int64_t sys_getcwd(uint64_t buffer, uint64_t size) {
    char directory[VFS_PATH_MAX];
    vfs_lock_acquire();
    string_copy(directory, linux_current_process()->current_directory, VFS_PATH_MAX);
    vfs_lock_release();
    uint64_t length = string_length(directory) + 1;
    if (size < length) return -ERANGE;
    if (copy_to_user(buffer, directory, length) < 0) return -EFAULT;
    return (int64_t)length;
}

/* The cwd is kept as the canonical name of the directory's dentry, so getcwd never shows ".." or symlinks. */
static int change_directory(const char *path) {
    dentry_t *dentry;
    int result = vfs_lookup_dentry(path, 1, &dentry);
    if (result < 0) return result;
    if (dentry->vnode->type != VFS_TYPE_DIR) result = -ENOTDIR;
    else result = vfs_permission(dentry->vnode, VFS_MAY_EXEC);
    linux_process_t *process = linux_current_process();
    vfs_lock_acquire();
    if (result == 0) result = dentry_path(dentry, process->current_directory, VFS_PATH_MAX);
    if (result == 0) {
        dentry_release(process->working_directory);
        process->working_directory = dentry;
    }
    vfs_lock_release();
    if (result < 0) dentry_release(dentry);
    return result;
}

static int64_t sys_chdir(uint64_t path_address) {
    char path[VFS_PATH_MAX];
    int result = linux_resolve_path(AT_FDCWD, path_address, path);
    return result < 0 ? result : change_directory(path);
}

static int64_t sys_fchdir(int64_t fd) {
    open_file_t *file = current_file(fd);
    if (!file) return -EBADF;
    char *path = kmalloc(VFS_PATH_MAX);
    int result = !file->dentry || file->type != VFS_TYPE_DIR ? -ENOTDIR : !path ? -ENOMEM : open_file_path(file, path, VFS_PATH_MAX);
    open_file_release(file);
    if (result == 0) result = change_directory(path);
    kfree(path);
    return result;
}

static int64_t sys_mkdirat(int64_t dirfd, uint64_t path_address, uint64_t mode) {
    char path[VFS_PATH_MAX];
    int result = linux_resolve_path((int)dirfd, path_address, path);
    if (result < 0) return result;
    uint32_t permissions = (uint32_t)mode & 07777 & ~linux_current_process()->umask;
    return vfs_create(path, VFS_TYPE_DIR | permissions, NULL);
}

static int64_t sys_mkdir(uint64_t path, uint64_t mode) { return sys_mkdirat(AT_FDCWD, path, mode); }

static int64_t sys_unlinkat(int64_t dirfd, uint64_t path_address, uint64_t flags) {
    if (flags & ~(uint64_t)AT_REMOVEDIR) return -EINVAL;
    char path[VFS_PATH_MAX];
    int result = linux_resolve_path((int)dirfd, path_address, path);
    if (result < 0) return result;
    return vfs_unlink(path, (flags & AT_REMOVEDIR) != 0);
}

static int64_t sys_unlink(uint64_t path) { return sys_unlinkat(AT_FDCWD, path, 0); }
static int64_t sys_rmdir(uint64_t path)  { return sys_unlinkat(AT_FDCWD, path, AT_REMOVEDIR); }

static int64_t sys_renameat2(int64_t old_dirfd, uint64_t old_address, int64_t new_dirfd, uint64_t new_address,
                             uint64_t flags) {
    if (flags) return -EINVAL;
    char *paths = kmalloc(2 * VFS_PATH_MAX);
    if (!paths) return -ENOMEM;
    int result = linux_resolve_path((int)old_dirfd, old_address, paths);
    if (result == 0) result = linux_resolve_path((int)new_dirfd, new_address, paths + VFS_PATH_MAX);
    if (result == 0) result = vfs_rename(paths, paths + VFS_PATH_MAX);
    kfree(paths);
    return result;
}

static int64_t sys_renameat(int64_t old_dirfd, uint64_t old_path, int64_t new_dirfd, uint64_t new_path) {
    return sys_renameat2(old_dirfd, old_path, new_dirfd, new_path, 0);
}
static int64_t sys_rename(uint64_t old_path, uint64_t new_path) {
    return sys_renameat2(AT_FDCWD, old_path, AT_FDCWD, new_path, 0);
}

static int64_t sys_symlinkat(uint64_t target_address, int64_t dirfd, uint64_t path_address) {
    char *target = kmalloc(VFS_PATH_MAX);
    if (!target) return -ENOMEM;
    char path[VFS_PATH_MAX];
    int result = linux_copy_path_from_user(target, target_address);
    if (result == 0) result = linux_resolve_path((int)dirfd, path_address, path);
    if (result == 0) result = vfs_symlink(target, path);
    kfree(target);
    return result;
}

static int64_t sys_symlink(uint64_t target, uint64_t path) { return sys_symlinkat(target, AT_FDCWD, path); }

/* ── readlink ────────────────────────────────────────────────────────── */

static int64_t copy_link_text(const char *text, uint64_t buffer, uint64_t size) {
    uint64_t length = string_length(text);
    if (length > size) length = size;
    if (copy_to_user(buffer, text, length) < 0) return -EFAULT;
    return (int64_t)length;
}

static int64_t sys_readlinkat(int64_t dirfd, uint64_t path_address, uint64_t buffer, uint64_t size) {
    if ((int64_t)size <= 0) return -EINVAL;
    char path[VFS_PATH_MAX];
    int result = linux_resolve_path((int)dirfd, path_address, path);
    if (result < 0) return result;
    vnode_t *vn;
    result = vfs_lookup_no_follow(path, &vn);
    if (result < 0) return result;
    char *target = vn->type == VFS_TYPE_LNK ? kmalloc(VFS_PATH_MAX) : NULL;
    int64_t length = vn->type != VFS_TYPE_LNK ? -EINVAL : !target ? -ENOMEM : vfs_readlink(vn, target, VFS_PATH_MAX - 1);
    if (length >= 0) {
        target[length] = '\0';
        length = copy_link_text(target, buffer, size);
    }
    kfree(target);
    vnode_release(vn);
    return length;
}

static int64_t sys_readlink(uint64_t path, uint64_t buffer, uint64_t size) {
    return sys_readlinkat(AT_FDCWD, path, buffer, size);
}

/* ── truncate, permissions, times ────────────────────────────────────── */

static int truncate_open_file(open_file_t *file, int64_t length) {
    if (length < 0 || !file->vnode || file->type != VFS_TYPE_REG) return -EINVAL;
    if ((file->status_flags & O_ACCMODE) == O_RDONLY) return -EINVAL;
    if ((uint64_t)length > fsize_limit()) return fsize_limit_exceeded();
    return vfs_truncate(file->vnode, (uint64_t)length);
}

static int64_t sys_ftruncate(int64_t fd, int64_t length) {
    open_file_t *file = current_file(fd);
    if (!file) return -EBADF;
    int result = truncate_open_file(file, length);
    open_file_release(file);
    return result;
}

static int64_t sys_truncate(uint64_t path_address, int64_t length) {
    char path[VFS_PATH_MAX];
    int result = linux_resolve_path(AT_FDCWD, path_address, path);
    if (result < 0) return result;
    vnode_t *vn;
    result = vfs_lookup(path, &vn);
    if (result < 0) return result;
    result = vn->type == VFS_TYPE_DIR ? -EISDIR : length < 0 ? -EINVAL : vfs_permission(vn, VFS_MAY_WRITE);
    if (result == 0 && (uint64_t)length > fsize_limit()) result = fsize_limit_exceeded();
    if (result == 0) result = vfs_truncate(vn, (uint64_t)length);
    vnode_release(vn);
    return result;
}

static int64_t sys_fchmodat(int64_t dirfd, uint64_t path, uint64_t mode) {
    vnode_t *vn;
    open_file_t *file;
    int result = lookup_at(dirfd, path, RESOLVE_FLAGS_EMPTY, &vn, &file);
    if (result < 0) return result;
    result = linux_change_mode(vn, (uint32_t)mode);
    vnode_release(vn);
    return result;
}

static int64_t sys_chmod(uint64_t path, uint64_t mode) { return sys_fchmodat(AT_FDCWD, path, mode); }
static int64_t sys_fchmod(int64_t fd, uint64_t mode) {
    open_file_t *file = current_file(fd);
    if (!file) return -EBADF;
    int result = file->vnode ? linux_change_mode(file->vnode, (uint32_t)mode) : 0;
    open_file_release(file);
    return result;
}

static int64_t sys_fchownat(int64_t dirfd, uint64_t path, uint64_t owner, uint64_t group, uint64_t flags) {
    vnode_t *vn;
    open_file_t *file;
    int result = lookup_at(dirfd, path, flags, &vn, &file);
    if (result < 0) return result;
    if (vn) result = linux_change_owner(vn, (uint32_t)owner, (uint32_t)group);
    vnode_release(vn);
    if (file) open_file_release(file);
    return result;
}

static int64_t sys_fchown(int64_t fd, uint64_t owner, uint64_t group) {
    open_file_t *file = current_file(fd);
    if (!file) return -EBADF;
    int result = file->vnode ? linux_change_owner(file->vnode, (uint32_t)owner, (uint32_t)group) : 0;
    open_file_release(file);
    return result;
}

static int64_t sys_chown(uint64_t path, uint64_t owner, uint64_t group) {
    return sys_fchownat(AT_FDCWD, path, owner, group, 0);
}
static int64_t sys_lchown(uint64_t path, uint64_t owner, uint64_t group) {
    return sys_fchownat(AT_FDCWD, path, owner, group, AT_SYMLINK_NOFOLLOW);
}

/* The time changes under the vnode's operation lock, like every other attribute. */
static void modification_time_touch(vnode_t *vnode) {
    int kernel = vfs_operation_begin(vnode);
    vnode->modification_time = linux_realtime_seconds();
    vfs_operation_end(kernel);
    vfs_notify_vnode(vnode, VFS_NOTIFY_ATTRIB);
}

static int64_t sys_utimensat(int64_t dirfd, uint64_t path, uint64_t times, uint64_t flags) {
    (void)times;
    vnode_t *vn;
    open_file_t *file;
    if (!path) {
        file = current_file(dirfd);
        if (!file) return -EBADF;
        vn = file->vnode;
        if (vn) vnode_retain(vn);
    } else {
        int result = lookup_at(dirfd, path, flags, &vn, &file);
        if (result < 0) return result;
    }
    int result = !vn || linux_owner_or_capable(vn) ? 0 : vfs_permission(vn, VFS_MAY_WRITE);
    if (vn && result == 0) modification_time_touch(vn);
    vnode_release(vn);
    if (file) open_file_release(file);
    return result;
}

static int64_t sys_flock(int64_t fd, uint64_t operation) {
    open_file_t *file = current_file(fd);
    if (!file) return -EBADF;
    int64_t result = file_lock_flock(file, (int)operation);
    open_file_release(file);
    return result;
}
/* fsync, fdatasync and syncfs commit the file's whole filesystem and flush the device cache. */
int64_t open_file_sync(open_file_t *file) {
    if (!file->vnode) return 0;
    vnode_t *vnode = file->vnode;
    vnode_retain(vnode);
    int result = vfs_sync(vnode);
    vnode_release(vnode);
    return result;
}
static int64_t sys_fsync(int64_t fd) {
    open_file_t *file = current_file(fd);
    if (!file) return -EBADF;
    int64_t result = open_file_sync(file);
    open_file_release(file);
    return result;
}
static int64_t sys_sync(void) { vfs_sync_all(); return 0; }

void linux_register_file_syscalls(syscall_fn_t *table) {
    SYSCALL(table, 0,   sys_read);
    SYSCALL(table, 1,   sys_write);
    SYSCALL(table, 2,   sys_open);
    SYSCALL(table, 3,   sys_close);
    SYSCALL(table, 4,   sys_stat);
    SYSCALL(table, 5,   sys_fstat);
    SYSCALL(table, 6,   sys_lstat);
    SYSCALL(table, 8,   sys_lseek);
    SYSCALL(table, 16,  sys_ioctl);
    SYSCALL(table, 17,  sys_pread64);
    SYSCALL(table, 18,  sys_pwrite64);
    SYSCALL(table, 19,  sys_readv);
    SYSCALL(table, 20,  sys_writev);
    SYSCALL(table, 21,  sys_access);
    SYSCALL(table, 22,  sys_pipe);
    SYSCALL(table, 32,  sys_dup);
    SYSCALL(table, 33,  sys_dup2);
    SYSCALL(table, 72,  sys_fcntl);
    SYSCALL(table, 73,  sys_flock);
    SYSCALL(table, 74,  sys_fsync);
    SYSCALL(table, 75,  sys_fsync);                 /* fdatasync */
    SYSCALL(table, 76,  sys_truncate);
    SYSCALL(table, 77,  sys_ftruncate);
    SYSCALL(table, 40,  sys_sendfile);
    SYSCALL(table, 79,  sys_getcwd);
    SYSCALL(table, 80,  sys_chdir);
    SYSCALL(table, 81,  sys_fchdir);
    SYSCALL(table, 82,  sys_rename);
    SYSCALL(table, 83,  sys_mkdir);
    SYSCALL(table, 84,  sys_rmdir);
    SYSCALL(table, 85,  sys_creat);
    SYSCALL(table, 87,  sys_unlink);
    SYSCALL(table, 88,  sys_symlink);
    SYSCALL(table, 89,  sys_readlink);
    SYSCALL(table, 90,  sys_chmod);
    SYSCALL(table, 91,  sys_fchmod);
    SYSCALL(table, 92,  sys_chown);
    SYSCALL(table, 93,  sys_fchown);
    SYSCALL(table, 94,  sys_lchown);
    SYSCALL(table, 162, sys_sync);
    SYSCALL(table, 306, sys_fsync);                 /* syncfs */
    SYSCALL(table, 217, sys_getdents64);
    SYSCALL(table, 257, sys_openat);
    SYSCALL(table, 258, sys_mkdirat);
    SYSCALL(table, 260, sys_fchownat);
    SYSCALL(table, 262, sys_newfstatat);
    SYSCALL(table, 263, sys_unlinkat);
    SYSCALL(table, 264, sys_renameat);
    SYSCALL(table, 266, sys_symlinkat);
    SYSCALL(table, 267, sys_readlinkat);
    SYSCALL(table, 268, sys_fchmodat);
    SYSCALL(table, 269, sys_faccessat);
    SYSCALL(table, 280, sys_utimensat);
    SYSCALL(table, 292, sys_dup3);
    SYSCALL(table, 293, sys_pipe2);
    SYSCALL(table, 295, sys_preadv);
    SYSCALL(table, 296, sys_pwritev);
    SYSCALL(table, 316, sys_renameat2);
    SYSCALL(table, 326, sys_copy_file_range);
    SYSCALL(table, 332, sys_statx);
    SYSCALL(table, 436, sys_close_range);
    SYSCALL(table, 439, sys_faccessat2);
}
