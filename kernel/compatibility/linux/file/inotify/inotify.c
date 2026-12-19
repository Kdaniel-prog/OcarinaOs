/* kernel/compatibility/linux/file/inotify/inotify.c — inotify_init1, inotify_add_watch, inotify_rm_watch and the event file; the watches live in kernel/vfs/notify.c (docs/kernel/filesystems.md, "Change notification"). */
#include "compatibility/linux/process/task.h"
#include "vfs/notify.h"
#include "vfs/vfs_lock.h"
#include "lib/data_structures/balanced_tree.h"
#include "mm/heap/heap.h"
#include <stddef.h>

#define IN_Q_OVERFLOW   0x00004000u
#define IN_IGNORED      0x00008000u
#define IN_ONLYDIR      0x01000000u
#define IN_DONT_FOLLOW  0x02000000u
#define IN_EXCL_UNLINK  0x04000000u
#define IN_MASK_CREATE  0x10000000u
#define IN_MASK_ADD     0x20000000u
#define IN_ISDIR        VFS_NOTIFY_ISDIR
#define IN_ONESHOT      0x80000000u
#define IN_UNMOUNT      0x00002000u
#define IN_ALL_BITS     (VFS_NOTIFY_EVENTS | IN_UNMOUNT | IN_Q_OVERFLOW | IN_IGNORED | IN_ONLYDIR | IN_DONT_FOLLOW | IN_EXCL_UNLINK | \
                         IN_MASK_CREATE | IN_MASK_ADD | IN_ISDIR | IN_ONESHOT)
#define IN_NONBLOCK     O_NONBLOCK
#define IN_CLOEXEC      O_CLOEXEC
#define INOTIFY_QUEUE_MAXIMUM       16384   /* fs.inotify.max_queued_events */
#define INOTIFY_WATCHES_MAXIMUM     8192    /* fs.inotify.max_user_watches, per instance here */
#define INOTIFY_INSTANCES_MAXIMUM   1024
#define EVENT_NAME_ALIGNMENT        16      /* names are padded to a multiple of sizeof(struct inotify_event) */
#define OVERFLOW_DESCRIPTOR         (-1)

/* struct inotify_event of the ABI. */
typedef struct inotify_header {
    int32_t  descriptor;
    uint32_t mask, cookie, length;
} inotify_header_t;

typedef struct inotify_event {
    struct inotify_event *next;
    inotify_header_t      header;
    char                  name[];   /* header.length bytes: the name, NUL and padding */
} inotify_event_t;

typedef struct inotify_instance {
    linux_wait_queue_t waiters;
    inotify_event_t   *first, *last;
    uint32_t           queued_events;
    uint32_t           queued_bytes;
    balanced_tree_t    watches;           /* by descriptor */
    uint32_t           watch_count;
    int32_t            last_descriptor;
} inotify_instance_t;

typedef struct inotify_watch {
    notify_watch_t       base;            /* first: the VFS hands this back */
    balanced_tree_node_t node;
    int32_t              descriptor;
    uint32_t             one_shot;
} inotify_watch_t;

static const file_operations_t inotify_operations;
static const notify_watch_operations_t watch_operations;
static uint32_t instance_count;   /* atomic: instances are created and closed without the kernel lock */

/* ── Event queue ─────────────────────────────────────────────────────── */

static uint32_t name_field_length(const char *name) {
    uint64_t length = string_length(name);
    return length ? (uint32_t)((length + EVENT_NAME_ALIGNMENT) / EVENT_NAME_ALIGNMENT * EVENT_NAME_ALIGNMENT) : 0;
}

static uint32_t event_size(const inotify_event_t *event) { return (uint32_t)sizeof(inotify_header_t) + event->header.length; }

/* Linux inotify_merge: an event equal to the newest queued one adds nothing. */
static int event_repeats(const inotify_instance_t *instance, const inotify_header_t *header, const char *name) {
    const inotify_event_t *last = instance->last;
    if (!last || last->header.descriptor != header->descriptor || last->header.mask != header->mask) return 0;
    if (last->header.cookie != header->cookie || last->header.length != header->length) return 0;
    return header->length == 0 || memory_equal(last->name, name, string_length(name) + 1);
}

static void event_append(inotify_instance_t *instance, inotify_header_t header, const char *name) {
    uint64_t name_length = string_length(name);
    inotify_event_t *event = kmalloc(sizeof(*event) + header.length);
    if (!event) return;
    event->next = NULL;
    event->header = header;
    if (header.length) { memory_set(event->name, 0, header.length); memory_copy(event->name, name, name_length); }
    if (instance->last) instance->last->next = event;
    else instance->first = event;
    instance->last = event;
    instance->queued_events++;
    instance->queued_bytes += event_size(event);
    linux_wait_queue_wake(&instance->waiters, POLLIN);
}

static void event_queue(inotify_instance_t *instance, inotify_header_t header, const char *name) {
    header.length = name_field_length(name);
    if (event_repeats(instance, &header, name)) return;
    if (instance->queued_events < INOTIFY_QUEUE_MAXIMUM) { event_append(instance, header, name); return; }
    if (instance->last && instance->last->header.mask == IN_Q_OVERFLOW) return;
    event_append(instance, (inotify_header_t){ .descriptor = OVERFLOW_DESCRIPTOR, .mask = IN_Q_OVERFLOW }, "");
}

static inotify_event_t *event_take(inotify_instance_t *instance) {
    inotify_event_t *event = instance->first;
    instance->first = event->next;
    if (!instance->first) instance->last = NULL;
    instance->queued_events--;
    instance->queued_bytes -= event_size(event);
    return event;
}

/* ── Watches ─────────────────────────────────────────────────────────── */

static int watch_less(const balanced_tree_node_t *first, const balanced_tree_node_t *second) {
    return BALANCED_TREE_ENTRY(first, inotify_watch_t, node)->descriptor < BALANCED_TREE_ENTRY(second, inotify_watch_t, node)->descriptor;
}

static inotify_watch_t *watch_by_descriptor(const inotify_instance_t *instance, int32_t descriptor) {
    inotify_watch_t key = { .descriptor = descriptor };
    balanced_tree_node_t *found = balanced_tree_find(&instance->watches, &key.node);
    return found ? BALANCED_TREE_ENTRY(found, inotify_watch_t, node) : NULL;
}

static inotify_instance_t *watch_instance(const inotify_watch_t *watch) { return (inotify_instance_t *)watch->base.owner; }

static void watch_destroy(inotify_watch_t *watch) {
    inotify_instance_t *instance = watch_instance(watch);
    balanced_tree_remove(&instance->watches, &watch->node);
    instance->watch_count--;
    vfs_notify_watch_detach(&watch->base);
    kfree(watch);
}

/* The watch ends with an IN_IGNORED event, unless the whole instance is closing. */
static void watch_remove(inotify_watch_t *watch) {
    inotify_instance_t *instance = watch_instance(watch);
    int32_t descriptor = watch->descriptor;
    watch_destroy(watch);
    event_queue(instance, (inotify_header_t){ .descriptor = descriptor, .mask = IN_IGNORED }, "");
}

static void watch_deliver(notify_watch_t *base, uint32_t mask, const char *name, uint32_t cookie) {
    inotify_watch_t *watch = BALANCED_TREE_ENTRY(base, inotify_watch_t, base);
    inotify_header_t header = { .descriptor = watch->descriptor, .mask = mask, .cookie = cookie };
    event_queue(watch_instance(watch), header, name);
    if (watch->one_shot) watch_remove(watch);
}

static void watch_node_deleted(notify_watch_t *base) { watch_remove(BALANCED_TREE_ENTRY(base, inotify_watch_t, base)); }

static const notify_watch_operations_t watch_operations = { .deliver = watch_deliver, .node_deleted = watch_node_deleted };

/* The next descriptor after the last one given out, so a removed one is not reused soon (Linux idr_alloc_cyclic). */
static int32_t descriptor_next(inotify_instance_t *instance) {
    do instance->last_descriptor = instance->last_descriptor == INT32_MAX ? 1 : instance->last_descriptor + 1;
    while (watch_by_descriptor(instance, instance->last_descriptor));
    return instance->last_descriptor;
}

static int watch_create(inotify_instance_t *instance, vnode_t *vnode, uint32_t arguments) {
    if (instance->watch_count >= INOTIFY_WATCHES_MAXIMUM) return -ENOSPC;
    inotify_watch_t *watch = kmalloc(sizeof(*watch));
    if (!watch) return -ENOMEM;
    *watch = (inotify_watch_t){ .base = { .operations = &watch_operations, .mask = arguments & VFS_NOTIFY_EVENTS, .owner = instance },
                                .descriptor = descriptor_next(instance), .one_shot = (arguments & IN_ONESHOT) != 0 };
    if (vfs_notify_watch_attach(vnode, &watch->base) < 0) { kfree(watch); return -ENOMEM; }
    balanced_tree_insert(&instance->watches, &watch->node);
    instance->watch_count++;
    return watch->descriptor;
}

/* Linux inotify_update_existing_watch: IN_MASK_CREATE refuses, IN_MASK_ADD adds, otherwise the mask is replaced. */
static int watch_update(inotify_watch_t *watch, uint32_t arguments) {
    if (arguments & IN_MASK_CREATE) return -EEXIST;
    uint32_t events = arguments & VFS_NOTIFY_EVENTS;
    if (arguments & IN_MASK_ADD) {
        events |= watch->base.mask;
        watch->one_shot |= (arguments & IN_ONESHOT) != 0;
    } else watch->one_shot = (arguments & IN_ONESHOT) != 0;
    watch->base.mask = events;
    return watch->descriptor;
}

/* ── The instance file ───────────────────────────────────────────────── */

/* Events whole, as many as fit; 0 when another reader took them first. */
static int64_t events_take(inotify_instance_t *instance, void *buffer, uint64_t count) {
    if (!instance->first) return 0;
    if (event_size(instance->first) > count) return -EINVAL;
    uint64_t copied = 0;
    while (instance->first && event_size(instance->first) <= count - copied) {
        inotify_event_t *event = event_take(instance);
        memory_copy((char *)buffer + copied, &event->header, event_size(event));
        copied += event_size(event);
        kfree(event);
    }
    return (int64_t)copied;
}

/* The queue is filled under the VFS lock, where change notifications are delivered. */
static int64_t inotify_read(open_file_t *file, void *buffer, uint64_t count) {
    inotify_instance_t *instance = file->private_data;
    for (;;) {
        int result = file_wait_ready(file, POLLIN);
        if (result < 0) return result;
        vfs_lock_acquire();
        int64_t taken = events_take(instance, buffer, count);
        vfs_lock_release();
        if (taken) return taken;
    }
}

static int inotify_poll(open_file_t *file, poll_table_t *table) {
    inotify_instance_t *instance = file->private_data;
    poll_wait(table, &instance->waiters);
    return instance->first ? POLLIN : 0;
}

#define FIONREAD_REQUEST 0x541B

static int64_t inotify_ioctl(open_file_t *file, uint64_t request, uint64_t argument) {
    inotify_instance_t *instance = file->private_data;
    if (request != FIONREAD_REQUEST) return -ENOTTY;
    return put_user((int32_t)instance->queued_bytes, argument);
}

static void inotify_release(open_file_t *file) {
    inotify_instance_t *instance = file->private_data;
    vfs_lock_acquire();
    for (balanced_tree_node_t *node; (node = balanced_tree_first(&instance->watches));)
        watch_destroy(BALANCED_TREE_ENTRY(node, inotify_watch_t, node));
    while (instance->first) kfree(event_take(instance));
    vfs_lock_release();
    kfree(instance);
    __atomic_sub_fetch(&instance_count, 1, __ATOMIC_RELAXED);
}

static const file_operations_t inotify_operations = {
    .read = inotify_read, .poll = inotify_poll, .ioctl = inotify_ioctl, .release = inotify_release, .lock_free = 1, .release_lock_free = 1,
};

/* ── System calls ────────────────────────────────────────────────────── */

/* The instance is counted before it is created, so racing callers cannot pass the limit together. */
static int64_t sys_inotify_init1(uint64_t flags) {
    if (flags & ~(uint64_t)(IN_NONBLOCK | IN_CLOEXEC)) return -EINVAL;
    if (__atomic_add_fetch(&instance_count, 1, __ATOMIC_RELAXED) > INOTIFY_INSTANCES_MAXIMUM) {
        __atomic_sub_fetch(&instance_count, 1, __ATOMIC_RELAXED);
        return -EMFILE;
    }
    inotify_instance_t *instance = kmalloc(sizeof(*instance));
    open_file_t *file = open_file_create(&inotify_operations, O_RDONLY | ((uint32_t)flags & IN_NONBLOCK), 0);
    if (!instance || !file) {
        kfree(instance);
        kfree(file);
        __atomic_sub_fetch(&instance_count, 1, __ATOMIC_RELAXED);
        return -ENOMEM;
    }
    memory_set(instance, 0, sizeof(*instance));
    instance->watches.less = watch_less;
    file->private_data = instance;
    return fd_install_current(file, (flags & IN_CLOEXEC) != 0);   /* a failed install releases the file, which uncounts it */
}

static int64_t sys_inotify_init(void) { return sys_inotify_init1(0); }

/* The instance's file with a reference, which keeps the instance alive while another thread closes the descriptor. */
static open_file_t *instance_file(int64_t descriptor, int *error) {
    open_file_t *file = fd_get_current_reference((int)descriptor);
    *error = !file ? -EBADF : file->operations != &inotify_operations ? -EINVAL : 0;
    if (*error && file) open_file_release(file);
    return *error ? NULL : file;
}

static int watch_add_path(inotify_instance_t *instance, uint64_t path_address, uint32_t arguments) {
    char path[VFS_PATH_MAX];
    vnode_t *vnode;
    int result = linux_resolve_path(AT_FDCWD, path_address, path);
    if (result != 0) return result;
    result = (arguments & IN_DONT_FOLLOW) ? vfs_lookup_no_follow(path, &vnode) : vfs_lookup(path, &vnode);
    if (result < 0) return result;
    if ((arguments & IN_ONLYDIR) && vnode->type != VFS_TYPE_DIR) result = -ENOTDIR;
    else if ((result = vfs_permission(vnode, VFS_MAY_READ)) == 0) {
        vfs_lock_acquire();
        notify_watch_t *existing = vfs_notify_watch_find(vnode, instance);
        result = existing ? watch_update(BALANCED_TREE_ENTRY(existing, inotify_watch_t, base), arguments) : watch_create(instance, vnode, arguments);
        vfs_lock_release();
    }
    vnode_release(vnode);
    return result;
}

static int64_t sys_inotify_add_watch(int64_t descriptor, uint64_t path_address, uint64_t mask) {
    uint32_t arguments = (uint32_t)mask;
    int error;
    open_file_t *file = instance_file(descriptor, &error);
    if (!file) return error;
    int result = !(arguments & IN_ALL_BITS) || ((arguments & IN_MASK_ADD) && (arguments & IN_MASK_CREATE)) ? -EINVAL
               : watch_add_path(file->private_data, path_address, arguments);
    open_file_release(file);
    return result;
}

static int64_t sys_inotify_rm_watch(int64_t descriptor, int64_t watch_descriptor) {
    int error;
    open_file_t *file = instance_file(descriptor, &error);
    if (!file) return error;
    vfs_lock_acquire();
    inotify_watch_t *watch = watch_by_descriptor(file->private_data, (int32_t)watch_descriptor);
    if (watch) watch_remove(watch);
    vfs_lock_release();
    open_file_release(file);
    return watch ? 0 : -EINVAL;
}

void linux_register_inotify_syscalls(syscall_fn_t *table) {
    SYSCALL(table, 253, sys_inotify_init);
    SYSCALL(table, 254, sys_inotify_add_watch);
    SYSCALL(table, 255, sys_inotify_rm_watch);
    SYSCALL(table, 294, sys_inotify_init1);
}
