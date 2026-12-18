/* kernel/compatibility/linux/synchronization/ntsync/ntsync.c — /dev/ntsync, the Linux 6.14 NT synchronization device Wine uses; see docs/kernel/linux-abi.md ("ntsync"). */
#include "ntsync.h"
#include "compatibility/linux/process/task.h"
#include "vfs/pseudo_filesystems/ramfs/ramfs.h"
#include "sched/sched.h"
#include "mm/heap/heap.h"
#include <stddef.h>

/* UAPI (include/uapi/linux/ntsync.h) */
struct ntsync_semaphore_arguments { uint32_t count; uint32_t maximum; };
struct ntsync_mutex_arguments     { uint32_t owner; uint32_t count; };
struct ntsync_event_arguments     { uint32_t manual; uint32_t signaled; };
struct ntsync_wait_arguments {
    uint64_t timeout;      /* absolute nanoseconds, UINT64_MAX = forever */
    uint64_t objects;      /* user array of int32 descriptors */
    uint32_t count, index, flags, owner, alert, pad;
};

#define NTSYNC_WAIT_REALTIME    0x1
#define NTSYNC_MAX_WAIT_COUNT   64
#define NTSYNC_IOCTL_TYPE       'N'
#define NTSYNC_IOC_CREATE_SEM   LINUX_IOW(NTSYNC_IOCTL_TYPE, 0x80, sizeof(struct ntsync_semaphore_arguments))
#define NTSYNC_IOC_SEM_RELEASE  LINUX_IOWR(NTSYNC_IOCTL_TYPE, 0x81, sizeof(uint32_t))
#define NTSYNC_IOC_WAIT_ANY     LINUX_IOWR(NTSYNC_IOCTL_TYPE, 0x82, sizeof(struct ntsync_wait_arguments))
#define NTSYNC_IOC_WAIT_ALL     LINUX_IOWR(NTSYNC_IOCTL_TYPE, 0x83, sizeof(struct ntsync_wait_arguments))
#define NTSYNC_IOC_CREATE_MUTEX LINUX_IOW(NTSYNC_IOCTL_TYPE, 0x84, sizeof(struct ntsync_mutex_arguments))
#define NTSYNC_IOC_MUTEX_UNLOCK LINUX_IOWR(NTSYNC_IOCTL_TYPE, 0x85, sizeof(struct ntsync_mutex_arguments))
#define NTSYNC_IOC_MUTEX_KILL   LINUX_IOW(NTSYNC_IOCTL_TYPE, 0x86, sizeof(uint32_t))
#define NTSYNC_IOC_CREATE_EVENT LINUX_IOW(NTSYNC_IOCTL_TYPE, 0x87, sizeof(struct ntsync_event_arguments))
#define NTSYNC_IOC_EVENT_SET    LINUX_IOR(NTSYNC_IOCTL_TYPE, 0x88, sizeof(uint32_t))
#define NTSYNC_IOC_EVENT_RESET  LINUX_IOR(NTSYNC_IOCTL_TYPE, 0x89, sizeof(uint32_t))
#define NTSYNC_IOC_EVENT_PULSE  LINUX_IOR(NTSYNC_IOCTL_TYPE, 0x8a, sizeof(uint32_t))
#define NTSYNC_IOC_SEM_READ     LINUX_IOR(NTSYNC_IOCTL_TYPE, 0x8b, sizeof(struct ntsync_semaphore_arguments))
#define NTSYNC_IOC_MUTEX_READ   LINUX_IOR(NTSYNC_IOCTL_TYPE, 0x8c, sizeof(struct ntsync_mutex_arguments))
#define NTSYNC_IOC_EVENT_READ   LINUX_IOR(NTSYNC_IOCTL_TYPE, 0x8d, sizeof(struct ntsync_event_arguments))

#define MISC_MAJOR              10
#define NTSYNC_MINOR            125   /* a dynamic misc minor, as Linux hands one out */
#define NOT_SIGNALED            (-1)
#define MUTEX_COUNT_MAXIMUM     0xFFFFFFFFu
#define NANOSECONDS_PER_SECOND  1000000000ULL

typedef enum { NTSYNC_SEMAPHORE, NTSYNC_MUTEX, NTSYNC_EVENT } ntsync_type_t;

/* One /dev/ntsync open: objects and waits only mix within one device (Linux ntsync_device). */
typedef struct ntsync_device {
    int reference_count;   /* the device file and every object */
} ntsync_device_t;

struct ntsync_wait;

typedef struct ntsync_entry {
    struct ntsync_entry   *previous, *next;
    struct ntsync_wait    *wait;
    struct ntsync_object  *object;
    open_file_t           *file;       /* referenced for the whole wait */
    uint32_t               index;
} ntsync_entry_t;

typedef struct ntsync_list { ntsync_entry_t *head, *tail; } ntsync_list_t;

typedef struct ntsync_object {
    ntsync_type_t    type;
    ntsync_device_t *device;
    union {
        struct { uint32_t count, maximum; } semaphore;
        struct { uint32_t count, owner; int owner_dead; } mutex;
        struct { int manual, signaled; } event;
    };
    ntsync_list_t       any_waiters;
    ntsync_list_t       all_waiters;
    uint32_t            all_waiter_count;   /* nonzero: a state change must try the wait-all waiters too */
    struct ntsync_wait *duplicate_marker;   /* WAIT_ALL setup: set while the object is already in the list */
} ntsync_object_t;

/* Kernel lock held throughout, so signaled needs no atomics: the first waker to claim the wait owns it. */
typedef struct ntsync_wait {
    thread_t      *thread;
    uint32_t       owner;
    int            signaled;    /* index of the object that satisfied the wait, NOT_SIGNALED before */
    int            owner_dead;
    uint32_t       count;       /* objects, without the alert event */
    uint32_t       total;       /* with the alert event */
    ntsync_entry_t entries[];
} ntsync_wait_t;

static const file_operations_t object_operations;

/* ── Lists ───────────────────────────────────────────────────────────── */

static void list_append(ntsync_list_t *list, ntsync_entry_t *entry) {
    entry->next = NULL;
    entry->previous = list->tail;
    if (list->tail) list->tail->next = entry; else list->head = entry;
    list->tail = entry;
}

static void list_remove(ntsync_list_t *list, ntsync_entry_t *entry) {
    if (entry->previous) entry->previous->next = entry->next; else list->head = entry->next;
    if (entry->next) entry->next->previous = entry->previous; else list->tail = entry->previous;
}

/* ── Object state and wake-ups ───────────────────────────────────────── */

static int object_signaled(const ntsync_object_t *object, uint32_t owner) {
    switch (object->type) {
    case NTSYNC_SEMAPHORE: return object->semaphore.count != 0;
    case NTSYNC_MUTEX:
        if (object->mutex.owner && object->mutex.owner != owner) return 0;
        return object->mutex.count < MUTEX_COUNT_MAXIMUM;
    default:               return object->event.signaled;
    }
}

/* Takes what the wait consumed: a semaphore count, mutex ownership, an auto-reset event. */
static void object_acquire(ntsync_object_t *object, ntsync_wait_t *wait) {
    switch (object->type) {
    case NTSYNC_SEMAPHORE: object->semaphore.count--; break;
    case NTSYNC_MUTEX:
        if (object->mutex.owner_dead) wait->owner_dead = 1;
        object->mutex.owner_dead = 0;
        object->mutex.count++;
        object->mutex.owner = wait->owner;
        break;
    default:
        if (!object->event.manual) object->event.signaled = 0;
        break;
    }
}

static void wait_satisfy(ntsync_wait_t *wait, int index) {
    wait->signaled = index;
    sched_wake(wait->thread);
}

/* A wait-all is satisfied only when every object is signaled for its owner at once. */
static void try_wake_all(ntsync_wait_t *wait) {
    if (wait->signaled != NOT_SIGNALED) return;
    for (uint32_t index = 0; index < wait->count; index++)
        if (!object_signaled(wait->entries[index].object, wait->owner)) return;
    for (uint32_t index = 0; index < wait->count; index++) object_acquire(wait->entries[index].object, wait);
    wait_satisfy(wait, 0);
}

/* Wait-any waiters in FIFO order, plus the alert events of wait-all waiters. */
static void try_wake_any(ntsync_object_t *object) {
    for (ntsync_entry_t *entry = object->any_waiters.head; entry; entry = entry->next) {
        if (!object_signaled(object, entry->wait->owner)) {
            if (object->type == NTSYNC_MUTEX && object->mutex.count < MUTEX_COUNT_MAXIMUM) continue;   /* owned by another */
            return;
        }
        if (entry->wait->signaled != NOT_SIGNALED) continue;
        object_acquire(object, entry->wait);
        wait_satisfy(entry->wait, (int)entry->index);
    }
}

static void object_changed(ntsync_object_t *object) {
    if (object->all_waiter_count)
        for (ntsync_entry_t *entry = object->all_waiters.head; entry; entry = entry->next) try_wake_all(entry->wait);
    try_wake_any(object);
}

/* ── Object ioctls ───────────────────────────────────────────────────── */

static int64_t semaphore_release(ntsync_object_t *object, uint64_t argument) {
    uint32_t count;
    if (get_user(count, argument) < 0) return -EFAULT;
    if (object->type != NTSYNC_SEMAPHORE) return -EINVAL;
    uint32_t previous = object->semaphore.count;
    if (count > object->semaphore.maximum - previous) return -EOVERFLOW;
    object->semaphore.count = previous + count;
    object_changed(object);
    return put_user(previous, argument);
}

static int64_t mutex_unlock(ntsync_object_t *object, uint64_t argument) {
    struct ntsync_mutex_arguments arguments;
    if (copy_from_user(&arguments, argument, sizeof(arguments)) < 0) return -EFAULT;
    if (!arguments.owner || object->type != NTSYNC_MUTEX) return -EINVAL;
    if (object->mutex.owner != arguments.owner) return -EPERM;
    uint32_t previous = object->mutex.count;
    if (!--object->mutex.count) object->mutex.owner = 0;
    object_changed(object);
    return put_user(previous, argument + offsetof(struct ntsync_mutex_arguments, count));
}

/* The owner thread died: the next acquirer gets EOWNERDEAD (Windows WAIT_ABANDONED). */
static int64_t mutex_kill(ntsync_object_t *object, uint64_t argument) {
    uint32_t owner;
    if (get_user(owner, argument) < 0) return -EFAULT;
    if (!owner || object->type != NTSYNC_MUTEX) return -EINVAL;
    if (object->mutex.owner != owner) return -EPERM;
    object->mutex.owner_dead = 1;
    object->mutex.owner = 0;
    object->mutex.count = 0;
    object_changed(object);
    return 0;
}

/* SET, PULSE (set, wake, reset) and RESET; all write back the previous state. */
static int64_t event_change(ntsync_object_t *object, uint64_t argument, uint64_t request) {
    if (object->type != NTSYNC_EVENT) return -EINVAL;
    uint32_t previous = (uint32_t)object->event.signaled;
    object->event.signaled = request != NTSYNC_IOC_EVENT_RESET;
    if (object->event.signaled) object_changed(object);
    if (request == NTSYNC_IOC_EVENT_PULSE) object->event.signaled = 0;
    return put_user(previous, argument);
}

static int64_t object_read(ntsync_object_t *object, uint64_t argument, ntsync_type_t type) {
    if (object->type != type) return -EINVAL;
    uint32_t state[2];
    switch (type) {
    case NTSYNC_SEMAPHORE: state[0] = object->semaphore.count; state[1] = object->semaphore.maximum; break;
    case NTSYNC_MUTEX:     state[0] = object->mutex.owner; state[1] = object->mutex.count; break;
    default:               state[0] = (uint32_t)object->event.manual; state[1] = (uint32_t)object->event.signaled; break;
    }
    if (copy_to_user(argument, state, sizeof(state)) < 0) return -EFAULT;
    return type == NTSYNC_MUTEX && object->mutex.owner_dead ? -EOWNERDEAD : 0;
}

static int64_t object_ioctl(open_file_t *file, uint64_t request, uint64_t argument) {
    ntsync_object_t *object = file->private_data;
    switch (request) {
    case NTSYNC_IOC_SEM_RELEASE:  return semaphore_release(object, argument);
    case NTSYNC_IOC_SEM_READ:     return object_read(object, argument, NTSYNC_SEMAPHORE);
    case NTSYNC_IOC_MUTEX_UNLOCK: return mutex_unlock(object, argument);
    case NTSYNC_IOC_MUTEX_KILL:   return mutex_kill(object, argument);
    case NTSYNC_IOC_MUTEX_READ:   return object_read(object, argument, NTSYNC_MUTEX);
    case NTSYNC_IOC_EVENT_SET:
    case NTSYNC_IOC_EVENT_RESET:
    case NTSYNC_IOC_EVENT_PULSE:  return event_change(object, argument, request);
    case NTSYNC_IOC_EVENT_READ:   return object_read(object, argument, NTSYNC_EVENT);
    default:                      return -ENOTTY;
    }
}

static void device_release_reference(ntsync_device_t *device) {
    if (--device->reference_count == 0) kfree(device);
}

static void object_release(open_file_t *file) {
    ntsync_object_t *object = file->private_data;
    device_release_reference(object->device);
    kfree(object);
}

static const file_operations_t object_operations = { .ioctl = object_ioctl, .release = object_release };

/* ── Creating objects ────────────────────────────────────────────────── */

/* Each object is an anonymous O_CLOEXEC file holding a device reference (Linux ntsync_obj_get_fd). */
static int64_t object_install(ntsync_device_t *device, ntsync_object_t *object) {
    object->device = device;
    open_file_t *file = open_file_create(&object_operations, O_RDWR, 0);
    if (!file) { kfree(object); return -ENOMEM; }
    file->private_data = object;
    device->reference_count++;
    return fd_install(fd_table_current(), file, 0, 1);
}

static int64_t object_create(ntsync_device_t *device, uint64_t request, uint64_t argument) {
    uint32_t values[2];
    if (copy_from_user(values, argument, sizeof(values)) < 0) return -EFAULT;
    if (request == NTSYNC_IOC_CREATE_SEM && values[0] > values[1]) return -EINVAL;
    if (request == NTSYNC_IOC_CREATE_MUTEX && !values[0] != !values[1]) return -EINVAL;
    ntsync_object_t *object = kmalloc(sizeof(ntsync_object_t));
    if (!object) return -ENOMEM;
    *object = (ntsync_object_t){ 0 };
    if (request == NTSYNC_IOC_CREATE_SEM) {
        object->type = NTSYNC_SEMAPHORE;
        object->semaphore.count = values[0];
        object->semaphore.maximum = values[1];
    } else if (request == NTSYNC_IOC_CREATE_MUTEX) {
        object->type = NTSYNC_MUTEX;
        object->mutex.owner = values[0];
        object->mutex.count = values[1];
    } else {
        object->type = NTSYNC_EVENT;
        object->event.manual = values[0] != 0;
        object->event.signaled = values[1] != 0;
    }
    return object_install(device, object);
}

/* ── WAIT_ANY and WAIT_ALL ───────────────────────────────────────────── */

static void wait_release_files(ntsync_wait_t *wait, uint32_t count) {
    for (uint32_t index = 0; index < count; index++) open_file_release(wait->entries[index].file);
    kfree(wait);
}

/* Linux setup_wait: every descriptor must be an object of this device; a wait-all names each object once. */
static int wait_setup(ntsync_device_t *device, const struct ntsync_wait_arguments *arguments, int all, ntsync_wait_t **out) {
    if (arguments->pad || (arguments->flags & ~NTSYNC_WAIT_REALTIME) || arguments->count > NTSYNC_MAX_WAIT_COUNT) return -EINVAL;
    int32_t descriptors[NTSYNC_MAX_WAIT_COUNT + 1];
    if (arguments->count && copy_from_user(descriptors, arguments->objects, arguments->count * sizeof(int32_t)) < 0) return -EFAULT;
    uint32_t total = arguments->count + (arguments->alert ? 1 : 0);
    if (arguments->alert) descriptors[arguments->count] = (int32_t)arguments->alert;
    ntsync_wait_t *wait = kmalloc(sizeof(ntsync_wait_t) + total * sizeof(ntsync_entry_t));
    if (!wait) return -ENOMEM;
    *wait = (ntsync_wait_t){ .thread = sched_current(), .owner = arguments->owner, .signaled = NOT_SIGNALED,
                             .count = arguments->count, .total = total };
    for (uint32_t index = 0; index < total; index++) {
        open_file_t *file = fd_get_reference(fd_table_current(), descriptors[index]);
        ntsync_object_t *object = file && file->operations == &object_operations ? file->private_data : NULL;
        int duplicate = object && all && index < arguments->count && object->duplicate_marker == wait;
        if (!object || object->device != device || duplicate) {
            if (file) open_file_release(file);
            for (uint32_t marked = 0; marked < index; marked++) wait->entries[marked].object->duplicate_marker = NULL;
            wait_release_files(wait, index);
            return -EINVAL;
        }
        if (all && index < arguments->count) object->duplicate_marker = wait;
        wait->entries[index] = (ntsync_entry_t){ .wait = wait, .object = object, .file = file, .index = index };
    }
    for (uint32_t index = 0; index < total; index++) wait->entries[index].object->duplicate_marker = NULL;
    *out = wait;
    return 0;
}

static uint64_t wait_deadline(const struct ntsync_wait_arguments *arguments) {
    if (arguments->timeout == UINT64_MAX) return 0;
    struct timespec timeout = { .tv_sec = (int64_t)(arguments->timeout / NANOSECONDS_PER_SECOND),
                                .tv_nsec = (int64_t)(arguments->timeout % NANOSECONDS_PER_SECOND) };
    return linux_deadline_nanoseconds(&timeout, (arguments->flags & NTSYNC_WAIT_REALTIME) ? CLOCK_REALTIME : CLOCK_MONOTONIC, 1);
}

/* Sleeps until satisfied, then reports success even if a signal or the deadline came too (Linux ntsync_wait_any). */
static int64_t wait_finish(ntsync_wait_t *wait, const struct ntsync_wait_arguments *arguments, uint64_t user_arguments) {
    int slept = WAIT_WOKEN;
    uint64_t deadline = wait_deadline(arguments);
    while (wait->signaled == NOT_SIGNALED && slept == WAIT_WOKEN) slept = linux_sleep_until(deadline);
    int64_t result;
    if (wait->signaled != NOT_SIGNALED) {
        result = wait->owner_dead ? -EOWNERDEAD : 0;
        if (put_user((uint32_t)wait->signaled, user_arguments + offsetof(struct ntsync_wait_arguments, index)) < 0) result = -EFAULT;
    } else {
        result = slept == WAIT_TIMED_OUT ? -ETIMEDOUT : -ERESTARTSYS;
    }
    return result;
}

static int64_t wait_any(ntsync_device_t *device, uint64_t user_arguments) {
    struct ntsync_wait_arguments arguments;
    if (copy_from_user(&arguments, user_arguments, sizeof(arguments)) < 0) return -EFAULT;
    ntsync_wait_t *wait;
    int setup = wait_setup(device, &arguments, 0, &wait);
    if (setup < 0) return setup;
    for (uint32_t index = 0; index < wait->total; index++) list_append(&wait->entries[index].object->any_waiters, &wait->entries[index]);
    for (uint32_t index = 0; index < wait->total && wait->signaled == NOT_SIGNALED; index++) try_wake_any(wait->entries[index].object);
    int64_t result = wait_finish(wait, &arguments, user_arguments);
    for (uint32_t index = 0; index < wait->total; index++) list_remove(&wait->entries[index].object->any_waiters, &wait->entries[index]);
    wait_release_files(wait, wait->total);
    return result;
}

/* The alert event is a wait-any entry checked after the objects, as the UAPI requires. */
static int64_t wait_all(ntsync_device_t *device, uint64_t user_arguments) {
    struct ntsync_wait_arguments arguments;
    if (copy_from_user(&arguments, user_arguments, sizeof(arguments)) < 0) return -EFAULT;
    ntsync_wait_t *wait;
    int setup = wait_setup(device, &arguments, 1, &wait);
    if (setup < 0) return setup;
    for (uint32_t index = 0; index < wait->count; index++) {
        ntsync_object_t *object = wait->entries[index].object;
        object->all_waiter_count++;
        list_append(&object->all_waiters, &wait->entries[index]);
    }
    ntsync_entry_t *alert = wait->total > wait->count ? &wait->entries[wait->count] : NULL;
    if (alert) list_append(&alert->object->any_waiters, alert);
    try_wake_all(wait);
    if (alert && wait->signaled == NOT_SIGNALED) try_wake_any(alert->object);
    int64_t result = wait_finish(wait, &arguments, user_arguments);
    for (uint32_t index = 0; index < wait->count; index++) {
        ntsync_object_t *object = wait->entries[index].object;
        list_remove(&object->all_waiters, &wait->entries[index]);
        object->all_waiter_count--;
    }
    if (alert) list_remove(&alert->object->any_waiters, alert);
    wait_release_files(wait, wait->total);
    return result;
}

/* ── The /dev/ntsync node ────────────────────────────────────────────── */

static int64_t device_ioctl(open_file_t *file, uint64_t request, uint64_t argument) {
    ntsync_device_t *device = file->private_data;
    switch (request) {
    case NTSYNC_IOC_CREATE_SEM:
    case NTSYNC_IOC_CREATE_MUTEX:
    case NTSYNC_IOC_CREATE_EVENT: return object_create(device, request, argument);
    case NTSYNC_IOC_WAIT_ANY:     return wait_any(device, argument);
    case NTSYNC_IOC_WAIT_ALL:     return wait_all(device, argument);
    default:                      return -ENOTTY;
    }
}

static void device_file_release(open_file_t *file) {
    device_release_reference(file->private_data);
    vnode_file_release(file);
}

static const file_operations_t device_file_operations = { .ioctl = device_ioctl, .release = device_file_release };

/* Every open gets its own device, as Linux ntsync_char_open does. */
static int device_open(vnode_t *vnode, open_file_t *file) {
    (void)vnode;
    ntsync_device_t *device = kmalloc(sizeof(ntsync_device_t));
    if (!device) return -ENOMEM;
    device->reference_count = 1;
    file->operations = &device_file_operations;
    file->private_data = device;
    return 0;
}

static vnode_ops_t device_node_operations = { .open = device_open };

void ntsync_create_device_node(vnode_t *device_directory) {
    vnode_t *node = ramfs_create_node(device_directory, "ntsync", VFS_TYPE_CHR, &device_node_operations, NULL);
    if (!node) return;
    node->represented_device = vfs_device_encode(MISC_MAJOR, NTSYNC_MINOR);
    node->permissions = 0666;
}
