#include "compatibility/linux/process/task.h"
#include "mm/heap/heap.h"
#include "vfs/pseudo_filesystems/ramfs/ramfs.h"
#include "vfs/vfs_lock.h"
#include "sched/timer.h"
#include <stddef.h>

extern volatile uint64_t tick_count;

#define EVENTFD_MAXIMUM       0xFFFFFFFFFFFFFFFEULL
#define EFD_CLOEXEC           O_CLOEXEC
#define EFD_NONBLOCK          O_NONBLOCK
#define TFD_CLOEXEC           O_CLOEXEC
#define TFD_NONBLOCK          O_NONBLOCK
#define MFD_ALLOW_SEALING     2
#define MFD_NOEXEC_SEAL       8
#define MFD_EXEC              0x10
#define MEMFD_PERMISSIONS     0777   /* like Linux; MFD_NOEXEC_SEAL drops the execute bits */
#define EXECUTE_BITS          0111
#define MEMFD_NAME_MAX        249
#define MEMFD_PREFIX          "/memfd:"
#define NANOSECONDS_PER_TICK  10000000LL
#define NANOSECONDS_PER_SECOND 1000000000LL

/* ── eventfd ─────────────────────────────────────────────────────────── */

/* lock guards counter; poll reads it without the lock. */
typedef struct eventfd {
    spinlock_t         lock;
    uint64_t           counter;
    int                semaphore;
    linux_wait_queue_t queue;
} eventfd_t;

static int eventfd_poll(open_file_t *file, poll_table_t *table) {
    eventfd_t *event = file->private_data;
    poll_wait(table, &event->queue);
    uint64_t counter = __atomic_load_n(&event->counter, __ATOMIC_ACQUIRE);
    int ready = 0;
    if (counter) ready |= POLLIN;
    if (counter < EVENTFD_MAXIMUM) ready |= POLLOUT;
    return ready;
}

/* The value a read takes, 0 while the counter is empty (another reader may have emptied it). */
static uint64_t eventfd_take(eventfd_t *event) {
    uint64_t flags = spinlock_acquire_save(&event->lock);
    uint64_t value = event->semaphore && event->counter ? 1 : event->counter;
    __atomic_store_n(&event->counter, event->counter - value, __ATOMIC_RELEASE);
    spinlock_release_restore(&event->lock, flags);
    return value;
}

static int64_t eventfd_read(open_file_t *file, void *buffer, uint64_t count) {
    eventfd_t *event = file->private_data;
    if (count < sizeof(uint64_t)) return -EINVAL;
    uint64_t value;
    while (!(value = eventfd_take(event))) {
        int result = file_wait_ready(file, POLLIN);
        if (result < 0) return result;
    }
    *(uint64_t *)buffer = value;
    linux_wait_queue_wake(&event->queue, POLLOUT);
    return sizeof(uint64_t);
}

typedef struct eventfd_addition {
    eventfd_t *event;
    uint64_t   value;
} eventfd_addition_t;

static int eventfd_has_room(void *context) {
    const eventfd_addition_t *addition = context;
    return EVENTFD_MAXIMUM - __atomic_load_n(&addition->event->counter, __ATOMIC_ACQUIRE) >= addition->value;
}

static int eventfd_add(const eventfd_addition_t *addition) {
    eventfd_t *event = addition->event;
    uint64_t flags = spinlock_acquire_save(&event->lock);
    int fits = EVENTFD_MAXIMUM - event->counter >= addition->value;
    if (fits) __atomic_store_n(&event->counter, event->counter + addition->value, __ATOMIC_RELEASE);
    spinlock_release_restore(&event->lock, flags);
    return fits;
}

static int64_t eventfd_write(open_file_t *file, const void *buffer, uint64_t count) {
    eventfd_t *event = file->private_data;
    if (count < sizeof(uint64_t)) return -EINVAL;
    eventfd_addition_t addition = { event, *(const uint64_t *)buffer };
    if (addition.value > EVENTFD_MAXIMUM) return -EINVAL;
    while (!eventfd_add(&addition)) {
        if (file_nonblocking(file)) return -EAGAIN;
        if (linux_wait_queue_sleep_unless(&event->queue, 0, eventfd_has_room, &addition) == WAIT_INTERRUPTED) return -ERESTARTSYS;
    }
    if (addition.value) linux_wait_queue_wake(&event->queue, POLLIN);
    return sizeof(uint64_t);
}

static void eventfd_release(open_file_t *file) {
    eventfd_t *event = file->private_data;
    linux_wait_queue_destroy(&event->queue);
    kfree(event);
}

static const file_operations_t eventfd_operations = {
    .read = eventfd_read, .write = eventfd_write, .poll = eventfd_poll, .release = eventfd_release, .lock_free = 1, .release_lock_free = 1,
};

int open_file_is_eventfd(const open_file_t *file) { return file->operations == &eventfd_operations; }

/* Linux eventfd_signal: adds 1 unless the counter is at its maximum. */
void eventfd_signal(open_file_t *file) {
    eventfd_t *event = file->private_data;
    uint64_t flags = spinlock_acquire_save(&event->lock);
    if (event->counter < EVENTFD_MAXIMUM) __atomic_store_n(&event->counter, event->counter + 1, __ATOMIC_RELEASE);
    spinlock_release_restore(&event->lock, flags);
    linux_wait_queue_wake(&event->queue, POLLIN);
}

static int64_t sys_eventfd2(uint64_t initial, uint64_t flags) {
    if (flags & ~(uint64_t)(EFD_CLOEXEC | EFD_NONBLOCK | EFD_SEMAPHORE)) return -EINVAL;
    eventfd_t *event = kmalloc(sizeof(eventfd_t));
    open_file_t *file = open_file_create(&eventfd_operations, O_RDWR | ((uint32_t)flags & EFD_NONBLOCK), 0);
    if (!event || !file) { kfree(event); kfree(file); return -ENOMEM; }
    memory_set(event, 0, sizeof(*event));
    event->counter   = (uint32_t)initial;
    event->semaphore = (flags & EFD_SEMAPHORE) != 0;
    file->private_data = event;
    return fd_install_current(file, (flags & EFD_CLOEXEC) != 0);
}

static int64_t sys_eventfd(uint64_t initial) { return sys_eventfd2(initial, 0); }

/* ── timerfd (10 ms tick resolution) ─────────────────────────────────── */

/* lock (interrupts off: the expiry runs in an interrupt) guards the expiration fields; settime_lock orders cancel and arm. */
typedef struct timerfd {
    timer_event_t      timer;            /* first member: expire() gets the timerfd */
    spinlock_t         lock;
    sleep_lock_t       settime_lock;     /* two timerfd_settime calls must not arm the event on two CPUs at once */
    int                clock;
    uint64_t           expiration_tick;  /* 0 = disarmed */
    uint64_t           interval_ticks;
    uint64_t           expirations;
    linux_wait_queue_t queue;
} timerfd_t;

/* Interrupt context: readers and pollers are woken by the services thread; periodic timers re-arm. */
static void timerfd_expire(timer_event_t *event) {
    timerfd_t *timer = (timerfd_t *)event;
    linux_wait_queue_wake_deferred(&timer->queue, POLLIN);
    uint64_t flags = spinlock_acquire_save(&timer->lock);
    uint64_t interval_ticks = timer->interval_ticks;
    spinlock_release_restore(&timer->lock, flags);
    if (interval_ticks) timer_event_arm(event, event->deadline + interval_ticks * NANOSECONDS_PER_TICK);
}

/* Called with the lock held. */
static void timerfd_update(timerfd_t *timer) {
    if (!timer->expiration_tick || tick_count < timer->expiration_tick) return;
    if (!timer->interval_ticks) {
        timer->expirations++;
        timer->expiration_tick = 0;
        return;
    }
    uint64_t periods = (tick_count - timer->expiration_tick) / timer->interval_ticks + 1;
    timer->expirations     += periods;
    timer->expiration_tick += periods * timer->interval_ticks;
}

static int timerfd_poll(open_file_t *file, poll_table_t *table) {
    timerfd_t *timer = file->private_data;
    poll_wait(table, &timer->queue);
    uint64_t flags = spinlock_acquire_save(&timer->lock);
    timerfd_update(timer);
    int ready = timer->expirations ? POLLIN : 0;
    spinlock_release_restore(&timer->lock, flags);
    return ready;
}

static void timerfd_release(open_file_t *file) {
    timerfd_t *timer = file->private_data;
    timer_event_cancel(&timer->timer);
    linux_wait_queue_destroy(&timer->queue);
    kfree(timer);
}

static int64_t timerfd_read(open_file_t *file, void *buffer, uint64_t count) {
    timerfd_t *timer = file->private_data;
    if (count < sizeof(uint64_t)) return -EINVAL;
    for (;;) {
        int result = file_wait_ready(file, POLLIN);
        if (result < 0) return result;
        uint64_t flags = spinlock_acquire_save(&timer->lock);
        timerfd_update(timer);
        uint64_t expirations = timer->expirations;
        timer->expirations = 0;
        spinlock_release_restore(&timer->lock, flags);
        if (expirations) {
            *(uint64_t *)buffer = expirations;
            return sizeof(uint64_t);
        }
    }
}

static const file_operations_t timerfd_operations = {
    .read = timerfd_read, .poll = timerfd_poll, .release = timerfd_release, .lock_free = 1, .release_lock_free = 1,
};

static int64_t sys_timerfd_create(uint64_t clock, uint64_t flags) {
    if (clock != CLOCK_REALTIME && clock != CLOCK_MONOTONIC && clock != CLOCK_BOOTTIME) return -EINVAL;
    if (flags & ~(uint64_t)(TFD_CLOEXEC | TFD_NONBLOCK)) return -EINVAL;
    timerfd_t *timer = kmalloc(sizeof(timerfd_t));
    open_file_t *file = open_file_create(&timerfd_operations, O_RDONLY | ((uint32_t)flags & TFD_NONBLOCK), 0);
    if (!timer || !file) { kfree(timer); kfree(file); return -ENOMEM; }
    memory_set(timer, 0, sizeof(*timer));
    timer_event_initialize(&timer->timer, timerfd_expire);
    timer->clock = (int)clock;
    file->private_data = timer;
    return fd_install_current(file, (flags & TFD_CLOEXEC) != 0);
}

/* The timerfd's file with a reference, so a close in another thread cannot free the timer during the call. */
static open_file_t *timerfd_file_from_fd(int64_t fd, int64_t *error) {
    open_file_t *file = fd_get_current_reference((int)fd);
    if (!file) { *error = -EBADF; return NULL; }
    if (file->operations == &timerfd_operations) return file;
    open_file_release(file);
    *error = -EINVAL;
    return NULL;
}

static void ticks_to_timespec(uint64_t ticks, struct timespec *time) {
    int64_t nanoseconds = (int64_t)ticks * NANOSECONDS_PER_TICK;
    time->tv_sec  = nanoseconds / NANOSECONDS_PER_SECOND;
    time->tv_nsec = nanoseconds % NANOSECONDS_PER_SECOND;
}

static void timerfd_current_value(timerfd_t *timer, struct itimerspec *value) {
    uint64_t flags = spinlock_acquire_save(&timer->lock);
    timerfd_update(timer);
    uint64_t interval_ticks = timer->interval_ticks, expiration_tick = timer->expiration_tick;
    spinlock_release_restore(&timer->lock, flags);
    ticks_to_timespec(interval_ticks, &value->it_interval);
    ticks_to_timespec(expiration_tick ? expiration_tick - tick_count : 0, &value->it_value);
}

static int timespec_valid(const struct timespec *time) {
    return time->tv_sec >= 0 && time->tv_nsec >= 0 && time->tv_nsec < NANOSECONDS_PER_SECOND;
}

/* Replaces the timer's setting and returns the old one in *old_value. */
static void timerfd_set(timerfd_t *timer, const struct itimerspec *value, int absolute, struct itimerspec *old_value) {
    sleep_lock_acquire(&timer->settime_lock);
    timerfd_current_value(timer, old_value);
    timer_event_cancel(&timer->timer);
    uint64_t expiration_tick = 0;
    if (value->it_value.tv_sec || value->it_value.tv_nsec)
        expiration_tick = linux_deadline_from_timespec(&value->it_value, timer->clock, absolute);
    uint64_t lock_flags = spinlock_acquire_save(&timer->lock);
    timer->expirations     = 0;
    timer->interval_ticks  = linux_timespec_to_ticks(&value->it_interval);
    timer->expiration_tick = expiration_tick;
    spinlock_release_restore(&timer->lock, lock_flags);
    if (expiration_tick) timer_event_arm(&timer->timer, expiration_tick * NANOSECONDS_PER_TICK);
    sleep_lock_release(&timer->settime_lock);
}

/* Linux order: copy the new value, check flags and value, find the timer, then write the old value back. */
static int64_t sys_timerfd_settime(int64_t fd, uint64_t flags, uint64_t new_address, uint64_t old_address) {
    struct itimerspec value;
    if (copy_from_user(&value, new_address, sizeof(value)) < 0) return -EFAULT;
    if ((flags & ~(uint64_t)TFD_TIMER_ABSTIME) || !timespec_valid(&value.it_value) || !timespec_valid(&value.it_interval))
        return -EINVAL;
    int64_t error = 0;
    open_file_t *file = timerfd_file_from_fd(fd, &error);
    if (!file) return error;
    struct itimerspec old_value;
    timerfd_set(file->private_data, &value, (flags & TFD_TIMER_ABSTIME) != 0, &old_value);
    open_file_release(file);
    return old_address ? copy_to_user(old_address, &old_value, sizeof(old_value)) : 0;
}

static int64_t sys_timerfd_gettime(int64_t fd, uint64_t value_address) {
    int64_t error = 0;
    open_file_t *file = timerfd_file_from_fd(fd, &error);
    if (!file) return error;
    struct itimerspec value;
    timerfd_current_value(file->private_data, &value);
    open_file_release(file);
    return copy_to_user(value_address, &value, sizeof(value));
}

/* ── memfd_create ────────────────────────────────────────────────────── */

static int64_t sys_memfd_create(uint64_t name_address, uint64_t flags) {
    if (flags & ~(uint64_t)(MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL | MFD_EXEC)) return -EINVAL;
    if ((flags & MFD_NOEXEC_SEAL) && (flags & MFD_EXEC)) return -EINVAL;
    char name[MEMFD_NAME_MAX + 1];
    int64_t length = copy_string_from_user(name, name_address, sizeof(name));
    if (length < 0) return -EFAULT;
    if (length > MEMFD_NAME_MAX) return -EINVAL;
    char path[sizeof(MEMFD_PREFIX) + MEMFD_NAME_MAX];
    string_copy(path, MEMFD_PREFIX, sizeof(path));
    string_copy(path + sizeof(MEMFD_PREFIX) - 1, name, sizeof(path) - sizeof(MEMFD_PREFIX) + 1);
    vnode_t *vn = ramfs_create_anonymous_file();
    if (!vn) return -ENOMEM;
    vn->flags |= VNODE_FLAG_SEALABLE;
    vn->permissions = (flags & MFD_NOEXEC_SEAL) ? MEMFD_PERMISSIONS & ~EXECUTE_BITS : MEMFD_PERMISSIONS;
    vn->seals = (flags & MFD_NOEXEC_SEAL) ? VNODE_SEAL_EXEC : (flags & MFD_ALLOW_SEALING) ? 0 : VNODE_SEAL_SEAL;
    open_file_t *file;
    int result = open_file_from_vnode(vn, path, O_RDWR, &file);
    vnode_release(vn);
    if (result < 0) return result;
    return fd_install_current(file, (flags & MFD_CLOEXEC) != 0);
}

/* Linux memfd_add_seals: on a file open for writing, before F_SEAL_SEAL; F_SEAL_WRITE needs no writable shared mapping. */
static int64_t seals_add(open_file_t *file, uint32_t seals) {
    vnode_t *vnode = file->vnode;
    if (!vnode || !(vnode->flags & VNODE_FLAG_SEALABLE) || (seals & ~(uint32_t)VNODE_SEALS_ALL)) return -EINVAL;
    if ((file->status_flags & O_ACCMODE) == O_RDONLY) return -EPERM;
    if (vnode->seals & VNODE_SEAL_SEAL) return -EPERM;
    if ((seals & VNODE_SEAL_EXEC) && (vnode->permissions & EXECUTE_BITS))
        seals |= VNODE_SEAL_SHRINK | VNODE_SEAL_GROW | VNODE_SEAL_WRITE | VNODE_SEAL_FUTURE_WRITE;
    if ((seals & VNODE_SEAL_WRITE) && !(vnode->seals & VNODE_SEAL_WRITE) && !vnode_writable_mappings_deny(vnode)) return -EBUSY;
    vnode->seals |= (uint8_t)seals;
    return 0;
}

/* Writes to a memfd check its seals under the VFS lock (ramfs), so seals change under it too. */
int64_t memfd_add_seals(open_file_t *file, uint32_t seals) {
    vfs_lock_acquire();
    int64_t result = seals_add(file, seals);
    vfs_lock_release();
    return result;
}

int64_t memfd_get_seals(open_file_t *file) {
    vnode_t *vnode = file->vnode;
    return vnode && (vnode->flags & VNODE_FLAG_SEALABLE) ? vnode->seals : -EINVAL;
}

void linux_register_event_syscalls(syscall_fn_t *table) {
    SYSCALL(table, 283, sys_timerfd_create);
    SYSCALL(table, 284, sys_eventfd);
    SYSCALL(table, 286, sys_timerfd_settime);
    SYSCALL(table, 287, sys_timerfd_gettime);
    SYSCALL(table, 290, sys_eventfd2);
    SYSCALL(table, 319, sys_memfd_create);
}
