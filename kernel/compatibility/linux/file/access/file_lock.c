#include "file_lock.h"
#include "compatibility/linux/process/task.h"
#include "lib/locks/sleep_lock.h"
#include "mm/heap/heap.h"
#include <stddef.h>

/* Ownership, wake-up and deadlock detection follow Linux fs/locks.c; see docs/kernel/linux-abi.md ("File locks"). */

#define LOCK_TABLE_BUCKETS     64
#define POINTER_ALIGNMENT_BITS 4
#define OFFSET_MAX             0x7FFFFFFFFFFFFFFFULL
#define DEADLOCK_SEARCH_DEPTH  10
#define DESCRIPTION_LOCK_PID   (-1)

typedef struct file_lock {
    const void       *owner;   /* fd_table_t for POSIX locks, open_file_t for OFD and flock locks */
    int32_t           pid;     /* reported by F_GETLK; DESCRIPTION_LOCK_PID for OFD locks */
    int16_t           type;    /* F_RDLCK, F_WRLCK, or F_UNLCK in a request */
    uint64_t          start;
    uint64_t          end;     /* inclusive; OFFSET_MAX means up to the end of the file, however far it grows */
    struct file_lock *next;
} file_lock_t;

/* Locks of one inode; exists only while the inode has locks or sleepers. */
typedef struct lock_context {
    const void          *inode;
    file_lock_t         *range_locks;   /* POSIX and OFD locks, which conflict with each other */
    file_lock_t         *flock_locks;
    linux_wait_queue_t   waiters;
    uint32_t             sleepers;      /* threads waiting on waiters, which keep the context allocated */
    uint64_t             generation;    /* counts lock changes, so a sleeper sees one made before it was queued */
    struct lock_context *next;
} lock_context_t;

/* A thread sleeping on a POSIX lock: one edge of the wait-for graph. */
typedef struct posix_waiter {
    const void          *owner;
    const void          *blocker_owner;
    struct posix_waiter *next;
} posix_waiter_t;

/* Guards the table, every context and the wait-for graph (docs/kernel/scheduler.md, "Lock order"); never held across a user copy. */
static sleep_lock_t    lock_table_lock = SLEEP_LOCK_INITIALIZER;
static lock_context_t *lock_table[LOCK_TABLE_BUCKETS];
static uint32_t        context_count;   /* atomic: a last close skips the table lock while no file has locks */
static posix_waiter_t *posix_waiters;

/* Pipes and sockets have no vnode: the object both ends share stands in for the inode. */
static const void *inode_of(const open_file_t *file) {
    if (file->vnode) return file->vnode;
    return file->private_data ? file->private_data : file;
}

static lock_context_t **bucket_of(const void *inode) {
    return &lock_table[((uint64_t)inode >> POINTER_ALIGNMENT_BITS) % LOCK_TABLE_BUCKETS];
}

static lock_context_t *context_find(const void *inode) {
    for (lock_context_t *context = *bucket_of(inode); context; context = context->next)
        if (context->inode == inode) return context;
    return NULL;
}

static lock_context_t *context_find_or_create(const void *inode) {
    lock_context_t *context = context_find(inode);
    if (context) return context;
    context = kmalloc(sizeof(lock_context_t));
    if (!context) return NULL;
    memory_set(context, 0, sizeof(lock_context_t));
    context->inode = inode;
    lock_context_t **bucket = bucket_of(inode);
    context->next = *bucket;
    *bucket = context;
    __atomic_add_fetch(&context_count, 1, __ATOMIC_RELEASE);
    return context;
}

static void context_release_if_unused(lock_context_t *context) {
    if (context->range_locks || context->flock_locks || context->sleepers) return;
    lock_context_t **link = bucket_of(context->inode);
    while (*link != context) link = &(*link)->next;
    *link = context->next;
    kfree(context);
    __atomic_sub_fetch(&context_count, 1, __ATOMIC_RELEASE);
}

static void context_wake(lock_context_t *context) {
    __atomic_add_fetch(&context->generation, 1, __ATOMIC_RELEASE);
    linux_wait_queue_wake_all(&context->waiters);
}

/* ── Ranges and conflicts ────────────────────────────────────────────── */

static int ranges_overlap(const file_lock_t *lock, uint64_t start, uint64_t end) {
    return lock->start <= end && start <= lock->end;
}

/* Overlapping or adjacent; end + 1 cannot overflow because offsets stop at OFFSET_MAX. */
static int ranges_touch(const file_lock_t *lock, uint64_t start, uint64_t end) {
    return lock->start <= end + 1 && start <= lock->end + 1;
}

static file_lock_t *find_conflict(file_lock_t *list, const file_lock_t *request) {
    for (file_lock_t *held = list; held; held = held->next)
        if (held->owner != request->owner && (held->type == F_WRLCK || request->type == F_WRLCK) &&
            ranges_overlap(held, request->start, request->end)) return held;
    return NULL;
}

static void lock_insert(file_lock_t **list, file_lock_t *lock) {
    lock->next = *list;
    *list = lock;
}

/* Returns 1 if the owner had locks in list. */
static int remove_owner_locks(file_lock_t **list, const void *owner) {
    int removed = 0;
    file_lock_t **link = list;
    while (*link) {
        file_lock_t *lock = *link;
        if (lock->owner != owner) { link = &lock->next; continue; }
        *link = lock->next;
        kfree(lock);
        removed = 1;
    }
    return removed;
}

/* ── Blocking and deadlock detection ─────────────────────────────────── */

static const void *blocker_of(const void *owner) {
    for (posix_waiter_t *waiter = posix_waiters; waiter; waiter = waiter->next)
        if (waiter->owner == owner) return waiter->blocker_owner;
    return NULL;
}

/* Follows the wait-for graph from the holder; coming back to the caller means a cycle. */
static int posix_wait_would_deadlock(const void *caller, const void *holder) {
    for (int step = 0; step < DEADLOCK_SEARCH_DEPTH && holder; step++) {
        holder = blocker_of(holder);
        if (holder == caller) return 1;
    }
    return 0;
}

static void posix_waiter_remove(posix_waiter_t *waiter) {
    posix_waiter_t **link = &posix_waiters;
    while (*link != waiter) link = &(*link)->next;
    *link = waiter->next;
}

typedef struct change_watch {
    const lock_context_t *context;
    uint64_t              generation;
} change_watch_t;

static int context_changed(void *argument) {
    const change_watch_t *watch = argument;
    return __atomic_load_n(&watch->context->generation, __ATOMIC_ACQUIRE) != watch->generation;
}

/* Sleeps without the table lock until a lock of the context changes; a POSIX sleeper publishes its wait-for edge meanwhile. */
static int wait_for_change(lock_context_t *context, const file_lock_t *request, const void *holder, int posix) {
    posix_waiter_t waiter = { .owner = request->owner, .blocker_owner = holder, .next = posix_waiters };
    if (posix) posix_waiters = &waiter;
    change_watch_t watch = { context, context->generation };
    context->sleepers++;
    sleep_lock_release(&lock_table_lock);
    int result = linux_wait_queue_sleep_unless(&context->waiters, 0, context_changed, &watch);
    sleep_lock_acquire(&lock_table_lock);
    context->sleepers--;
    if (posix) posix_waiter_remove(&waiter);
    return result;
}

/* 0 once nothing in *list conflicts with request; -EAGAIN, -EDEADLK or -ERESTARTSYS otherwise. */
static int wait_until_free(lock_context_t *context, file_lock_t **list, const file_lock_t *request, int blocking,
                           int posix) {
    for (;;) {
        file_lock_t *conflict = find_conflict(*list, request);
        if (!conflict) return 0;
        if (!blocking) return -EAGAIN;
        if (posix && posix_wait_would_deadlock(request->owner, conflict->owner)) return -EDEADLK;
        if (wait_for_change(context, request, conflict->owner, posix) == WAIT_INTERRUPTED) return -ERESTARTSYS;
    }
}

/* ── POSIX and OFD record locks ──────────────────────────────────────── */

/* Absorbs the owner's same-type locks that touch [*start, *end] into that range. */
static void merge_neighbours(lock_context_t *context, const file_lock_t *request, uint64_t *start, uint64_t *end) {
    file_lock_t **link = &context->range_locks;
    while (*link) {
        file_lock_t *lock = *link;
        if (lock->owner != request->owner || lock->type != request->type || !ranges_touch(lock, *start, *end)) {
            link = &lock->next;
            continue;
        }
        if (lock->start < *start) *start = lock->start;
        if (lock->end > *end) *end = lock->end;
        *link = lock->next;
        kfree(lock);
        link = &context->range_locks;   /* the wider range may now touch a lock already passed */
    }
}

/* Cuts [start, end] out of the owner's locks, splitting one into *spare if needed; 1 if anything changed. */
static int cut_range(lock_context_t *context, const void *owner, uint64_t start, uint64_t end, file_lock_t **spare) {
    int changed = 0;
    file_lock_t **link = &context->range_locks;
    while (*link) {
        file_lock_t *lock = *link;
        if (lock->owner != owner || !ranges_overlap(lock, start, end)) { link = &lock->next; continue; }
        changed = 1;
        if (lock->start < start && lock->end > end) {
            file_lock_t *tail = *spare;
            *spare = NULL;
            *tail = *lock;
            tail->start = end + 1;
            lock->end = start - 1;
            lock_insert(&context->range_locks, tail);
        } else if (lock->start < start) {
            lock->end = start - 1;
        } else if (lock->end > end) {
            lock->start = end + 1;
        } else {
            *link = lock->next;
            kfree(lock);
            continue;
        }
        link = &lock->next;
    }
    return changed;
}

/* Both records are allocated first, so a failure leaves the locks unchanged. */
static int range_lock_apply(lock_context_t *context, const file_lock_t *request) {
    int locking = request->type != F_UNLCK;
    file_lock_t *spare = kmalloc(sizeof(file_lock_t));
    file_lock_t *added = locking ? kmalloc(sizeof(file_lock_t)) : NULL;
    if (!spare || (locking && !added)) { kfree(spare); kfree(added); return -ENOLCK; }
    uint64_t start = request->start, end = request->end;
    if (locking) merge_neighbours(context, request, &start, &end);
    if (cut_range(context, request->owner, start, end, &spare)) context_wake(context);
    if (locking) {
        *added = *request;
        added->start = start;
        added->end = end;
        lock_insert(&context->range_locks, added);
    }
    kfree(spare);
    return 0;
}

static int range_lock_set_locked(const void *inode, const file_lock_t *request, int blocking, int posix) {
    int locking = request->type != F_UNLCK;
    lock_context_t *context = locking ? context_find_or_create(inode) : context_find(inode);
    if (!context) return locking ? -ENOLCK : 0;
    int result = locking ? wait_until_free(context, &context->range_locks, request, blocking, posix) : 0;
    if (result == 0) result = range_lock_apply(context, request);
    context_release_if_unused(context);
    return result;
}

static int range_lock_set(const void *inode, const file_lock_t *request, int blocking, int posix) {
    sleep_lock_acquire(&lock_table_lock);
    int result = range_lock_set_locked(inode, request, blocking, posix);
    sleep_lock_release(&lock_table_lock);
    return result;
}

/* Fills the kernel copy of the caller's struct flock; the caller copies it out after the table lock is dropped. */
static void report_conflict(const void *inode, const file_lock_t *request, struct flock *user_lock) {
    sleep_lock_acquire(&lock_table_lock);
    lock_context_t *context = context_find(inode);
    const file_lock_t *conflict = context ? find_conflict(context->range_locks, request) : NULL;
    if (!conflict) user_lock->l_type = F_UNLCK;
    else {
        user_lock->l_type   = conflict->type;
        user_lock->l_whence = SEEK_SET;
        user_lock->l_start  = (int64_t)conflict->start;
        user_lock->l_len    = conflict->end == OFFSET_MAX ? 0 : (int64_t)(conflict->end - conflict->start + 1);
        user_lock->l_pid    = conflict->pid;
    }
    sleep_lock_release(&lock_table_lock);
}

/* l_whence, l_start and l_len to an inclusive byte range, with the checks of Linux flock_to_posix_lock. */
static int range_from_user(const open_file_t *file, const struct flock *user_lock, file_lock_t *request) {
    int64_t base;
    switch (user_lock->l_whence) {
    case SEEK_SET: base = 0; break;
    case SEEK_CUR: base = (int64_t)file->position; break;
    case SEEK_END: base = file->vnode ? (int64_t)file->vnode->size : 0; break;
    default: return -EINVAL;
    }
    if (user_lock->l_start > (int64_t)OFFSET_MAX - base) return -EOVERFLOW;
    int64_t start = base + user_lock->l_start, end;
    if (start < 0) return -EINVAL;
    if (user_lock->l_len > 0) {
        if (user_lock->l_len - 1 > (int64_t)OFFSET_MAX - start) return -EOVERFLOW;
        end = start + user_lock->l_len - 1;
    } else if (user_lock->l_len < 0) {
        if (start + user_lock->l_len < 0) return -EINVAL;
        end = start - 1;
        start += user_lock->l_len;
    } else {
        end = (int64_t)OFFSET_MAX;
    }
    request->start = (uint64_t)start;
    request->end   = (uint64_t)end;
    return 0;
}

static int access_allows(const open_file_t *file, int type) {
    uint32_t access = file->status_flags & O_ACCMODE;
    if (type == F_RDLCK) return access == O_RDONLY || access == O_RDWR;
    if (type == F_WRLCK) return access == O_WRONLY || access == O_RDWR;
    return 1;
}

/* Whether fd of table still names file: a close during an F_SETLKW wait replaced it. */
static int descriptor_names(fd_table_t *table, int fd, const open_file_t *file) {
    open_file_t *current = fd_get_reference(table, fd);
    if (current) open_file_release(current);
    return current == file;
}

static int64_t record_lock_control(open_file_t *file, fd_table_t *table, const record_lock_call_t *call) {
    int fd = call->fd, command = call->command;
    uint64_t argument = call->argument;
    if (file->status_flags & O_PATH) return -EBADF;
    struct flock user_lock;
    if (copy_from_user(&user_lock, argument, sizeof(user_lock)) < 0) return -EFAULT;
    int description_lock = command == F_OFD_GETLK || command == F_OFD_SETLK || command == F_OFD_SETLKW;
    int testing = command == F_GETLK || command == F_OFD_GETLK;
    if (user_lock.l_type != F_RDLCK && user_lock.l_type != F_WRLCK && (testing || user_lock.l_type != F_UNLCK))
        return -EINVAL;
    if (description_lock && user_lock.l_pid != 0) return -EINVAL;
    file_lock_t request = {
        .owner = description_lock ? (const void *)file : (const void *)table,
        .pid   = description_lock ? DESCRIPTION_LOCK_PID : linux_pid(linux_current_process()),
        .type  = user_lock.l_type,
    };
    int result = range_from_user(file, &user_lock, &request);
    if (result < 0) return result;
    if (testing) {
        report_conflict(inode_of(file), &request, &user_lock);
        return copy_to_user(argument, &user_lock, sizeof(user_lock));
    }
    if (!access_allows(file, request.type)) return -EBADF;
    if (!description_lock) __atomic_store_n(&table->posix_locks_used, 1, __ATOMIC_SEQ_CST);
    result = range_lock_set(inode_of(file), &request, command == F_SETLKW || command == F_OFD_SETLKW,
                            !description_lock);
    /* A close() during the wait dropped the process's locks; as on Linux, this one goes too. */
    if (result == 0 && !description_lock && request.type != F_UNLCK && !descriptor_names(table, fd, file)) {
        request.type = F_UNLCK;
        range_lock_set(inode_of(file), &request, 0, 1);
        result = -EBADF;
    }
    return result;
}

/* The table is held by a reference: F_SETLKW sleeps, and another thread may unshare it meanwhile. */
int64_t file_lock_fcntl(open_file_t *file, const record_lock_call_t *call) {
    fd_table_t *table = fd_table_current_reference();
    if (!table) return -EBADF;
    int64_t result = record_lock_control(file, table, call);
    fd_table_release(table);
    return result;
}

/* ── flock ───────────────────────────────────────────────────────────── */

/* As on Linux, a conversion drops the old lock before it waits for the new one, so it is not atomic. */
static int flock_set_locked(const void *inode, const file_lock_t *request, int blocking) {
    int locking = request->type != F_UNLCK;
    lock_context_t *context = locking ? context_find_or_create(inode) : context_find(inode);
    if (!context) return locking ? -ENOLCK : 0;
    file_lock_t **link = &context->flock_locks;
    while (*link && (*link)->owner != request->owner) link = &(*link)->next;
    if (*link && (*link)->type == request->type) return 0;
    if (*link) {
        file_lock_t *previous = *link;
        *link = previous->next;
        kfree(previous);
        context_wake(context);
    }
    int result = 0;
    if (locking) {
        file_lock_t *added = kmalloc(sizeof(file_lock_t));
        result = added ? wait_until_free(context, &context->flock_locks, request, blocking, 0) : -ENOLCK;
        if (result == 0) {
            *added = *request;
            lock_insert(&context->flock_locks, added);
        } else {
            kfree(added);
        }
    }
    context_release_if_unused(context);
    return result;
}

static int flock_set(const void *inode, const file_lock_t *request, int blocking) {
    sleep_lock_acquire(&lock_table_lock);
    int result = flock_set_locked(inode, request, blocking);
    sleep_lock_release(&lock_table_lock);
    return result;
}

int64_t file_lock_flock(open_file_t *file, int operation) {
    if (file->status_flags & O_PATH) return -EBADF;
    int16_t type;
    switch (operation & ~LOCK_NB) {
    case LOCK_SH: type = F_RDLCK; break;
    case LOCK_EX: type = F_WRLCK; break;
    case LOCK_UN: type = F_UNLCK; break;
    default: return -EINVAL;
    }
    file_lock_t request = {
        .owner = file, .pid = linux_pid(linux_current_process()), .type = type, .start = 0, .end = OFFSET_MAX,
    };
    return flock_set(inode_of(file), &request, !(operation & LOCK_NB));
}

/* ── Release on close and exit ───────────────────────────────────────── */

void file_lock_release_process_locks(open_file_t *file, fd_table_t *table) {
    sleep_lock_acquire(&lock_table_lock);
    lock_context_t *context = context_find(inode_of(file));
    if (context && remove_owner_locks(&context->range_locks, table)) context_wake(context);
    if (context) context_release_if_unused(context);
    sleep_lock_release(&lock_table_lock);
}

/* A file's own locks were placed while it was referenced, so they happen before its last release reads the count. */
void file_lock_release_description_locks(open_file_t *file) {
    if (!__atomic_load_n(&context_count, __ATOMIC_ACQUIRE)) return;
    sleep_lock_acquire(&lock_table_lock);
    lock_context_t *context = context_find(inode_of(file));
    int removed = context && remove_owner_locks(&context->range_locks, file);
    removed |= context && remove_owner_locks(&context->flock_locks, file);
    if (removed) context_wake(context);
    if (context) context_release_if_unused(context);
    sleep_lock_release(&lock_table_lock);
}
