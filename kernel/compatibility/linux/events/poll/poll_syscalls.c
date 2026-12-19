#include "compatibility/linux/process/task.h"
#include "mm/heap/heap.h"
#include "lib/data_structures/balanced_tree.h"
#include "lib/locks/sleep_lock.h"
#include "sched/kernel_lock.h"
#include <stddef.h>

extern volatile uint64_t tick_count;

#define NANOSECONDS_PER_MILLISECOND 1000000
#define POLL_ALWAYS_REPORTED        (POLLERR | POLLHUP | POLLNVAL)
#define SELECT_READ_EVENTS          (POLLIN | POLLHUP | POLLERR)
#define SELECT_WRITE_EVENTS         (POLLOUT | POLLERR)
#define SELECT_EXCEPT_EVENTS        POLLPRI
#define BITS_PER_WORD               64
#define EPOLL_MAX_EVENTS            (1 << 16)
#define EPOLL_MAX_NESTS             4
#define EPOLL_EXCLUSIVE_ALLOWED     (POLLIN | POLLOUT | POLLERR | POLLHUP | EPOLLWAKEUP | EPOLLET | EPOLLEXCLUSIVE)
#define EPOLL_CLOEXEC               O_CLOEXEC
#define POLL_STACK_DESCRIPTORS      16             /* typical poll sets stay on the stack, larger ones use the heap */

static uint64_t deadline_from_milliseconds(int64_t milliseconds) {
    if (milliseconds < 0) return 0;
    struct timespec duration = {
        .tv_sec  = milliseconds / 1000,
        .tv_nsec = (milliseconds % 1000) * NANOSECONDS_PER_MILLISECOND,
    };
    return linux_deadline_from_timespec(&duration, CLOCK_MONOTONIC, 0);
}

/* Deadline from an optional user timespec (0 = none); -EFAULT if it cannot be read. */
static int deadline_from_user_timespec(uint64_t timeout_address, uint64_t *deadline) {
    *deadline = 0;
    if (!timeout_address) return 0;
    struct timespec timeout;
    if (copy_from_user(&timeout, timeout_address, sizeof(timeout)) < 0) return -EFAULT;
    *deadline = linux_deadline_from_timespec(&timeout, CLOCK_MONOTONIC, 0);
    return 0;
}

/* Applies a temporary signal mask for ppoll/pselect/epoll_pwait; the original is restored after the handler. */
int signal_mask_apply_temporary(uint64_t mask_address, uint64_t mask_size) {
    if (!mask_address) return 0;
    if (mask_size != sizeof(uint64_t)) return -EINVAL;
    uint64_t mask;
    if (get_user(mask, mask_address) < 0) return -EFAULT;
    linux_thread_t *self = linux_current_thread();
    self->saved_blocked_signals = self->blocked_signals;
    self->restore_saved_mask    = 1;
    signal_mask_set(self, mask);
    return 0;
}

/* Keeps the temporary mask only when a signal is about to be delivered. */
void signal_mask_finish_temporary(int64_t result) {
    linux_thread_t *self = linux_current_thread();
    if (!self->restore_saved_mask || result == -EINTR) return;
    signal_mask_set(self, self->saved_blocked_signals);
    self->restore_saved_mask = 0;
}

/* ── poll ────────────────────────────────────────────────────────────── */

/* Each descriptor is looked up again on every pass and held only while it is polled (the poll set keeps its own references). */
static int poll_descriptor(poll_set_t *set, int fd, int register_queues) {
    open_file_t *file = fd_get_call_reference(fd);
    if (!file) return POLLNVAL;
    int mask = poll_set_file(set, file, register_queues);
    open_file_release(file);
    return mask;
}

static int64_t do_poll(struct pollfd *descriptors, uint64_t count, uint64_t deadline) {
    poll_set_t set;
    poll_set_initialize(&set);
    int64_t result;
    for (int pass = 0; ; pass++) {
        int64_t ready = 0;
        set.woken = 0;
        for (uint64_t index = 0; index < count; index++) {
            struct pollfd *entry = &descriptors[index];
            entry->revents = 0;
            if (entry->fd < 0) continue;
            int mask = poll_descriptor(&set, entry->fd, pass == 0);
            if (mask & POLLIN)  mask |= POLLRDNORM;
            if (mask & POLLOUT) mask |= POLLWRNORM;
            entry->revents = (int16_t)(mask & (entry->events | POLL_ALWAYS_REPORTED));
            if (entry->revents) ready++;
        }
        if (ready) { result = ready; break; }
        if (set.error) { result = set.error; break; }
        if (deadline && tick_count >= deadline) { result = 0; break; }
        if (poll_set_sleep(&set, deadline) == WAIT_INTERRUPTED) { result = -EINTR; break; }
    }
    poll_set_finish(&set);
    return result;
}

/* Like Linux do_sys_poll: one copy in, and every revents is written back, even after -EINTR. */
static int64_t poll_with_deadline(uint64_t descriptors_address, uint64_t count, uint64_t deadline) {
    if (count > fd_open_limit()) return -EINVAL;
    struct pollfd stack_descriptors[POLL_STACK_DESCRIPTORS];
    struct pollfd *descriptors = stack_descriptors;
    if (count > POLL_STACK_DESCRIPTORS) {
        descriptors = kmalloc(count * sizeof(struct pollfd));
        if (!descriptors) return -ENOMEM;
    }
    int64_t result = copy_from_user(descriptors, descriptors_address, count * sizeof(struct pollfd));
    if (result == 0) {
        result = do_poll(descriptors, count, deadline);
        for (uint64_t index = 0; index < count; index++) {
            uint64_t revents_address = descriptors_address + index * sizeof(struct pollfd) + offsetof(struct pollfd, revents);
            if (put_user(descriptors[index].revents, revents_address) < 0) { result = -EFAULT; break; }
        }
    }
    if (descriptors != stack_descriptors) kfree(descriptors);
    return result;
}

static int64_t sys_poll(uint64_t descriptors, uint64_t count, int64_t timeout) {
    if ((int32_t)timeout == 0) return poll_with_deadline(descriptors, count, tick_count);
    return poll_with_deadline(descriptors, count, deadline_from_milliseconds((int32_t)timeout));
}

static int64_t sys_ppoll(uint64_t descriptors, uint64_t count, uint64_t timeout_address, uint64_t mask, uint64_t mask_size) {
    uint64_t deadline;
    int result = deadline_from_user_timespec(timeout_address, &deadline);
    if (result < 0) return result;
    result = signal_mask_apply_temporary(mask, mask_size);
    if (result < 0) return result;
    int64_t ready = poll_with_deadline(descriptors, count, deadline);
    signal_mask_finish_temporary(ready);
    return ready;
}

/* ── select ──────────────────────────────────────────────────────────── */

static int bit_test(const uint64_t *set, int index) { return set && (set[index / BITS_PER_WORD] >> (index % BITS_PER_WORD)) & 1; }
static void bit_set(uint64_t *set, int index)       { set[index / BITS_PER_WORD] |= 1ULL << (index % BITS_PER_WORD); }

static int descriptor_open(int fd) {
    open_file_t *file = fd_get_current_reference(fd);
    if (file) open_file_release(file);
    return file != NULL;
}

/* The poll part of select: the bits of sets become pollfd entries and the ready ones are written back. */
static int64_t select_sets(int count, uint64_t *sets[3], const uint64_t set_addresses[3], uint64_t deadline) {
    static const int events[3] = { SELECT_READ_EVENTS, SELECT_WRITE_EVENTS, SELECT_EXCEPT_EVENTS };
    uint64_t set_bytes = (uint64_t)((count + BITS_PER_WORD - 1) / BITS_PER_WORD) * sizeof(uint64_t);
    struct pollfd *descriptors = kmalloc((uint64_t)(count ? count : 1) * sizeof(struct pollfd));
    if (!descriptors) return -ENOMEM;
    uint64_t used = 0;
    for (int fd = 0; fd < count; fd++) {
        int16_t wanted = 0;
        for (int kind = 0; kind < 3; kind++) if (bit_test(sets[kind], fd)) wanted |= (int16_t)events[kind];
        if (!wanted) continue;
        if (!descriptor_open(fd)) { kfree(descriptors); return -EBADF; }
        descriptors[used++] = (struct pollfd){ .fd = fd, .events = wanted };
    }
    int64_t result = do_poll(descriptors, used, deadline);
    if (result >= 0) {
        for (int kind = 0; kind < 3; kind++) if (sets[kind]) memory_set(sets[kind], 0, set_bytes);
        result = 0;
        for (uint64_t index = 0; index < used; index++) {
            for (int kind = 0; kind < 3; kind++) {
                if (!sets[kind] || !(descriptors[index].revents & events[kind])) continue;
                if (!(descriptors[index].events & events[kind])) continue;
                bit_set(sets[kind], descriptors[index].fd);
                result++;
            }
        }
        for (int kind = 0; kind < 3; kind++)
            if (sets[kind] && copy_to_user(set_addresses[kind], sets[kind], set_bytes) < 0) result = -EFAULT;
    }
    kfree(descriptors);
    return result;
}

/* Linux core_sys_select: count is clamped to the descriptor table size, each set is copied in and out once. */
static int64_t do_select(int count, const uint64_t set_addresses[3], uint64_t deadline) {
    if (count < 0) return -EINVAL;
    fd_table_t *table = fd_table_current_reference();
    if (!table) return -EBADF;
    uint32_t capacity = __atomic_load_n(&table->capacity, __ATOMIC_ACQUIRE);
    fd_table_release(table);
    if ((uint32_t)count > capacity) count = (int)capacity;
    uint64_t set_bytes = (uint64_t)((count + BITS_PER_WORD - 1) / BITS_PER_WORD) * sizeof(uint64_t);
    uint64_t *set_storage = kmalloc(3 * set_bytes + sizeof(uint64_t));
    if (!set_storage) return -ENOMEM;
    uint64_t *sets[3];
    for (int kind = 0; kind < 3; kind++) {
        sets[kind] = set_addresses[kind] ? set_storage + kind * (set_bytes / sizeof(uint64_t)) : NULL;
        if (sets[kind] && copy_from_user(sets[kind], set_addresses[kind], set_bytes) < 0) { kfree(set_storage); return -EFAULT; }
    }
    int64_t result = select_sets(count, sets, set_addresses, deadline);
    kfree(set_storage);
    return result;
}

static int64_t sys_select(int64_t count, uint64_t read_set, uint64_t write_set, uint64_t except_set,
                          uint64_t timeout_address) {
    uint64_t deadline = 0;
    if (timeout_address) {
        struct timeval timeout;
        if (copy_from_user(&timeout, timeout_address, sizeof(timeout)) < 0) return -EFAULT;
        struct timespec duration = { .tv_sec = timeout.tv_sec, .tv_nsec = timeout.tv_usec * 1000 };
        deadline = linux_deadline_from_timespec(&duration, CLOCK_MONOTONIC, 0);
    }
    const uint64_t set_addresses[3] = { read_set, write_set, except_set };
    return do_select((int)count, set_addresses, deadline);
}

/* Linux reads the sixth argument { const sigset_t *mask; size_t size; } first, then the timeout, then the mask. */
static int64_t sys_pselect6(int64_t count, uint64_t read_set, uint64_t write_set, uint64_t except_set,
                            uint64_t timeout_address, uint64_t mask_argument) {
    uint64_t mask_pair[2] = { 0, 0 };
    if (mask_argument && copy_from_user(mask_pair, mask_argument, sizeof(mask_pair)) < 0) return -EFAULT;
    uint64_t deadline;
    int result = deadline_from_user_timespec(timeout_address, &deadline);
    if (result < 0) return result;
    result = signal_mask_apply_temporary(mask_pair[0], mask_pair[1]);
    if (result < 0) return result;
    const uint64_t set_addresses[3] = { read_set, write_set, except_set };
    int64_t ready = do_select((int)count, set_addresses, deadline);
    signal_mask_finish_temporary(ready);
    return ready;
}

/* ── epoll ───────────────────────────────────────────────────────────── */

/* One entry on a wait queue the watched file registered; its wake-up puts the interest on the ready list. */
typedef struct epoll_hook {
    linux_wait_entry_t      wait;           /* first member */
    linux_wait_queue_t     *queue;
    struct epoll_interest  *interest;
    struct epoll_hook      *next;
} epoll_hook_t;

typedef struct epoll_interest {
    balanced_tree_node_t    node;           /* in the instance's tree, ordered by (file, fd) */
    int                     fd;
    open_file_t            *file;           /* not referenced: the last release of the file removes the interest */
    uint32_t                events;
    uint64_t                data;
    struct epoll_instance  *instance;
    epoll_hook_t           *hooks;
    int                     disabled;       /* EPOLLONESHOT fired; EPOLL_CTL_MOD re-arms */
    int                     ready;          /* on the ready list */
    uint64_t                requeued_scan;  /* level-triggered: put back by this scan */
    struct epoll_interest  *ready_next;
    struct epoll_interest  *ready_previous;
    struct epoll_interest  *file_next;      /* the file's interests, for epoll_forget_file */
    struct epoll_interest  *file_previous;
} epoll_interest_t;

/* mutex: the tree, hooks and scans; ready_lock: the ready list and the flags wake-ups read (docs/kernel/linux-abi.md, "epoll"). */
typedef struct epoll_instance {
    balanced_tree_t         interests;
    sleep_lock_t            mutex;
    spinlock_t              ready_lock;
    int                     reference_count; /* the epoll file and each teardown waiting for mutex */
    epoll_interest_t       *ready_first;    /* interests whose file woke since they were last reported */
    epoll_interest_t       *ready_last;
    uint64_t                scan;           /* epoll_wait passes over the ready list */
    linux_wait_queue_t      waiters;        /* epoll_wait callers and pollers of the epoll file */
} epoll_instance_t;

static const file_operations_t epoll_operations;
/* Every open file's epoll_interests list: a file may be watched by instances whose mutexes are not held together. */
static spinlock_t file_interests_lock = SPINLOCK_INITIALIZER;
/* Adding an epoll file to another runs one at a time, so the loop check sees a still graph (Linux epnested_mutex). */
static sleep_lock_t nesting_lock = SLEEP_LOCK_INITIALIZER;

static int interest_less(const balanced_tree_node_t *first, const balanced_tree_node_t *second) {
    const epoll_interest_t *left = (const epoll_interest_t *)first, *right = (const epoll_interest_t *)second;
    if (left->file != right->file) return (uintptr_t)left->file < (uintptr_t)right->file;
    return left->fd < right->fd;
}

static void ready_append(epoll_interest_t *interest) {
    epoll_instance_t *instance = interest->instance;
    interest->ready = 1;
    interest->ready_next = NULL;
    interest->ready_previous = instance->ready_last;
    if (instance->ready_last) instance->ready_last->ready_next = interest;
    else instance->ready_first = interest;
    instance->ready_last = interest;
}

static void ready_remove(epoll_interest_t *interest) {
    epoll_instance_t *instance = interest->instance;
    if (interest->ready_previous) interest->ready_previous->ready_next = interest->ready_next;
    else instance->ready_first = interest->ready_next;
    if (interest->ready_next) interest->ready_next->ready_previous = interest->ready_previous;
    else instance->ready_last = interest->ready_previous;
    interest->ready = 0;
}

/* Puts the interest on the ready list if events concern it and wakes the instance's waiters (nested epolls see POLLIN). */
static int interest_mark_ready(epoll_interest_t *interest, uint32_t events) {
    epoll_instance_t *instance = interest->instance;
    uint64_t flags = spinlock_acquire_save(&instance->ready_lock);
    int wanted = !interest->disabled && (events & (interest->events | POLLERR | POLLHUP));
    int appended = wanted && !interest->ready;
    if (appended) ready_append(interest);
    spinlock_release_restore(&instance->ready_lock, flags);
    if (appended) linux_wait_queue_wake(&instance->waiters, POLLIN);
    return wanted != 0;
}

/* Wake-up callback (Linux ep_poll_callback): O(1), so epoll_wait only visits files that woke. Runs under the queue lock. */
static int epoll_hook_wake(linux_wait_entry_t *wait, int events) {
    return interest_mark_ready(((epoll_hook_t *)wait)->interest, (uint32_t)events);
}

typedef struct epoll_registration {
    poll_table_t      table;                /* first member */
    epoll_interest_t *interest;
    int               error;
} epoll_registration_t;

static void epoll_register_queue(poll_table_t *table, linux_wait_queue_t *queue) {
    epoll_registration_t *registration = (epoll_registration_t *)table;
    epoll_interest_t *interest = registration->interest;
    epoll_hook_t *hook = kmalloc(sizeof(epoll_hook_t));
    if (!hook) { registration->error = -ENOMEM; return; }
    *hook = (epoll_hook_t){ .wait = { .wake = epoll_hook_wake, .exclusive = (interest->events & EPOLLEXCLUSIVE) != 0 },
                            .queue = queue, .interest = interest, .next = interest->hooks };
    interest->hooks = hook;
    linux_wait_queue_add(queue, &hook->wait);
}

static void file_interest_link(open_file_t *file, epoll_interest_t *interest) {
    uint64_t flags = spinlock_acquire_save(&file_interests_lock);
    interest->file_next = file->epoll_interests;
    if (file->epoll_interests) file->epoll_interests->file_previous = interest;
    file->epoll_interests = interest;
    spinlock_release_restore(&file_interests_lock, flags);
}

static void file_interest_unlink(epoll_interest_t *interest) {
    uint64_t flags = spinlock_acquire_save(&file_interests_lock);
    if (interest->file_previous) interest->file_previous->file_next = interest->file_next;
    else interest->file->epoll_interests = interest->file_next;
    if (interest->file_next) interest->file_next->file_previous = interest->file_previous;
    spinlock_release_restore(&file_interests_lock, flags);
}

/* Under the instance mutex. */
static void interest_destroy(epoll_interest_t *interest) {
    epoll_instance_t *instance = interest->instance;
    while (interest->hooks) {
        epoll_hook_t *hook = interest->hooks;
        interest->hooks = hook->next;
        linux_wait_queue_remove(hook->queue, &hook->wait);
        kfree(hook);
    }
    uint64_t flags = spinlock_acquire_save(&instance->ready_lock);
    if (interest->ready) ready_remove(interest);
    spinlock_release_restore(&instance->ready_lock, flags);
    balanced_tree_remove(&instance->interests, &interest->node);
    file_interest_unlink(interest);
    kfree(interest);
}

static void instance_release(epoll_instance_t *instance) {
    if (__atomic_sub_fetch(&instance->reference_count, 1, __ATOMIC_ACQ_REL) > 0) return;
    linux_wait_queue_destroy(&instance->waiters);
    kfree(instance);
}

/* The file's first interest, with a reference to its instance taken while the interest cannot be destroyed. */
static epoll_interest_t *file_interest_first(open_file_t *file, epoll_instance_t **instance) {
    uint64_t flags = spinlock_acquire_save(&file_interests_lock);
    epoll_interest_t *interest = file->epoll_interests;
    *instance = interest ? interest->instance : NULL;
    if (interest) __atomic_add_fetch(&interest->instance->reference_count, 1, __ATOMIC_RELAXED);
    spinlock_release_restore(&file_interests_lock, flags);
    return interest;
}

/* No interest is added to a file at its last release; one still first once the mutex is held was not destroyed meanwhile. */
void epoll_forget_file(open_file_t *file) {
    epoll_instance_t *instance;
    epoll_interest_t *interest;
    while ((interest = file_interest_first(file, &instance))) {
        sleep_lock_acquire(&instance->mutex);
        if (__atomic_load_n(&file->epoll_interests, __ATOMIC_ACQUIRE) == interest) interest_destroy(interest);
        sleep_lock_release(&instance->mutex);
        instance_release(instance);
    }
}

static uint32_t interest_ready_events(const epoll_interest_t *interest) {
    open_file_t *file = interest->file;
    int locked = !file->operations->lock_free;
    if (locked) kernel_lock_acquire();
    uint32_t events = (uint32_t)file_poll(file) & (interest->events | POLLERR | POLLHUP);
    if (locked) kernel_lock_release();
    return events;
}

/* Readable once a file on the ready list really is ready; only the ready list is visited. */
/* Under the mutex no interest leaves the ready list; wake-ups only append, so the walk sees each one at most once. */
static int epoll_file_poll(open_file_t *file, poll_table_t *table) {
    epoll_instance_t *instance = file->private_data;
    poll_wait(table, &instance->waiters);
    sleep_lock_acquire(&instance->mutex);
    int ready = 0;
    for (epoll_interest_t *interest = __atomic_load_n(&instance->ready_first, __ATOMIC_ACQUIRE); interest && !ready;
         interest = __atomic_load_n(&interest->ready_next, __ATOMIC_ACQUIRE))
        ready = !interest->disabled && interest_ready_events(interest);
    sleep_lock_release(&instance->mutex);
    return ready ? POLLIN : 0;
}

static void epoll_file_release(open_file_t *file) {
    epoll_instance_t *instance = file->private_data;
    sleep_lock_acquire(&instance->mutex);
    for (balanced_tree_node_t *node; (node = balanced_tree_first(&instance->interests)); )
        interest_destroy((epoll_interest_t *)node);
    sleep_lock_release(&instance->mutex);
    instance_release(instance);
}

static const file_operations_t epoll_operations = { .poll = epoll_file_poll, .release = epoll_file_release, .lock_free = 1, .release_lock_free = 1 };

static int64_t sys_epoll_create1(uint64_t flags) {
    if (flags & ~(uint64_t)EPOLL_CLOEXEC) return -EINVAL;
    epoll_instance_t *instance = kmalloc(sizeof(epoll_instance_t));
    open_file_t *file = open_file_create(&epoll_operations, O_RDWR, 0);
    if (!instance || !file) { kfree(instance); kfree(file); return -ENOMEM; }
    *instance = (epoll_instance_t){ .interests = { .less = interest_less }, .mutex = SLEEP_LOCK_INITIALIZER, .reference_count = 1 };
    file->private_data = instance;
    return fd_install_current(file, (flags & EPOLL_CLOEXEC) != 0);
}

static int64_t sys_epoll_create(int64_t size) { return size <= 0 ? -EINVAL : sys_epoll_create1(0); }

/* The epoll file behind fd with a reference (epoll_wait sleeps), or NULL with *error set. */
static open_file_t *epoll_file_from_fd(int64_t fd, int64_t *error) {
    open_file_t *file = fd_get_call_reference((int)fd);
    if (!file) { *error = -EBADF; return NULL; }
    if (file->operations == &epoll_operations) return file;
    open_file_release(file);
    *error = -EINVAL;
    return NULL;
}

static int epoll_nesting_too_deep(epoll_instance_t *target, const epoll_instance_t *instance, int depth);

/* Visits every interest below node and follows the nested epoll files. */
static int subtree_too_deep(const balanced_tree_node_t *node, const epoll_instance_t *instance, int depth) {
    if (!node) return 0;
    const epoll_interest_t *interest = (const epoll_interest_t *)node;
    if (interest->file->operations == &epoll_operations &&
        epoll_nesting_too_deep(interest->file->private_data, instance, depth + 1))
        return 1;
    return subtree_too_deep(node->left, instance, depth) || subtree_too_deep(node->right, instance, depth);
}

/* Linux ep_loop_check: adding target must not close a cycle or nest more than EPOLL_MAX_NESTS levels; instance is never locked. */
static int epoll_nesting_too_deep(epoll_instance_t *target, const epoll_instance_t *instance, int depth) {
    if (target == instance || depth > EPOLL_MAX_NESTS) return 1;
    sleep_lock_acquire(&target->mutex);
    int too_deep = subtree_too_deep(target->interests.root, instance, depth);
    sleep_lock_release(&target->mutex);
    return too_deep;
}

/* Polls the file after a change; ready files go on the ready list at once. */
static void interest_check(epoll_interest_t *interest) {
    uint32_t events = interest_ready_events(interest);
    if (events) interest_mark_ready(interest, events);
}

/* Hooks the interest on the target's wait queues; a file that is not lock_free still polls under the kernel lock. */
static int interest_register(epoll_interest_t *interest) {
    open_file_t *target = interest->file;
    epoll_registration_t registration = { .table = { .register_queue = epoll_register_queue }, .interest = interest };
    if (!target->operations->poll) return 0;
    int locked = !target->operations->lock_free;
    if (locked) kernel_lock_acquire();
    target->operations->poll(target, &registration.table);
    if (locked) kernel_lock_release();
    return registration.error;
}

/* One epoll_ctl request; target is the file behind fd, held by a reference. */
typedef struct epoll_change {
    uint64_t                  operation;
    int                       fd;
    open_file_t              *target;
    const struct epoll_event *event;
} epoll_change_t;

static int interest_add(epoll_instance_t *instance, const epoll_change_t *change) {
    open_file_t *target = change->target;
    const struct epoll_event *event = change->event;
    epoll_interest_t *interest = kmalloc(sizeof(epoll_interest_t));
    if (!interest) return -ENOMEM;
    *interest = (epoll_interest_t){ .fd = change->fd, .file = target, .events = event->events, .data = event->data, .instance = instance };
    balanced_tree_insert(&instance->interests, &interest->node);
    file_interest_link(target, interest);
    int error = interest_register(interest);
    if (error) { interest_destroy(interest); return error; }
    interest_check(interest);
    return 0;
}

static int interest_modify(epoll_interest_t *interest, const struct epoll_event *event) {
    if ((interest->events | event->events) & EPOLLEXCLUSIVE) return -EINVAL;
    uint64_t flags = spinlock_acquire_save(&interest->instance->ready_lock);
    interest->events   = event->events;
    interest->data     = event->data;
    interest->disabled = 0;
    spinlock_release_restore(&interest->instance->ready_lock, flags);
    interest_check(interest);
    return 0;
}

static int64_t epoll_control(epoll_instance_t *instance, const epoll_change_t *change) {
    epoll_interest_t key = { .fd = change->fd, .file = change->target };
    epoll_interest_t *interest = (epoll_interest_t *)balanced_tree_find(&instance->interests, &key.node);
    switch (change->operation) {
    case EPOLL_CTL_ADD: return interest ? -EEXIST : interest_add(instance, change);
    case EPOLL_CTL_MOD: return interest ? interest_modify(interest, change->event) : -ENOENT;
    case EPOLL_CTL_DEL:
        if (!interest) return -ENOENT;
        interest_destroy(interest);
        return 0;
    default:
        return -EINVAL;
    }
}

/* Linux do_epoll_ctl's first checks: an instance never watches itself, EPOLLEXCLUSIVE is only for files that are not epoll. */
static int epoll_change_valid(const epoll_instance_t *instance, const epoll_change_t *change) {
    if (change->target->private_data == instance) return 0;
    if (change->operation != EPOLL_CTL_ADD || !(change->event->events & EPOLLEXCLUSIVE)) return 1;
    return change->target->operations != &epoll_operations && !(change->event->events & ~EPOLL_EXCLUSIVE_ALLOWED);
}

/* Adding an epoll file checks for loops under the nesting lock alone, before the instance mutex, as Linux does. */
static int64_t epoll_control_locked(epoll_instance_t *instance, const epoll_change_t *change) {
    if (!epoll_change_valid(instance, change)) return -EINVAL;
    int nesting = change->operation == EPOLL_CTL_ADD && change->target->operations == &epoll_operations;
    if (nesting) sleep_lock_acquire(&nesting_lock);
    int64_t result = nesting && epoll_nesting_too_deep(change->target->private_data, instance, 1) ? -ELOOP : 0;
    if (result == 0) {
        sleep_lock_acquire(&instance->mutex);
        result = epoll_control(instance, change);
        sleep_lock_release(&instance->mutex);
    }
    if (nesting) sleep_lock_release(&nesting_lock);
    return result;
}

static int64_t sys_epoll_ctl(int64_t epoll_fd, uint64_t operation, int64_t fd, uint64_t event_address) {
    struct epoll_event event = { 0 };
    if (operation != EPOLL_CTL_DEL && copy_from_user(&event, event_address, sizeof(event)) < 0) return -EFAULT;
    int64_t error = 0;
    open_file_t *file = epoll_file_from_fd(epoll_fd, &error);
    if (!file) return error;
    open_file_t *target = fd_get_current_reference((int)fd);
    int64_t result = -EBADF;
    if (target) result = epoll_control_locked(file->private_data, &(epoll_change_t){ operation, (int)fd, target, &event });
    if (target) open_file_release(target);
    open_file_release(file);
    return result;
}

typedef struct epoll_wait_request {
    uint64_t events_address;
    int64_t  maximum;
    uint64_t deadline;
} epoll_wait_request_t;

/* The first ready interest this scan has not put back yet, taken off the list. */
static epoll_interest_t *ready_take(epoll_instance_t *instance, uint64_t scan) {
    uint64_t flags = spinlock_acquire_save(&instance->ready_lock);
    epoll_interest_t *interest = instance->ready_first;
    if (interest && interest->requeued_scan == scan) interest = NULL;
    if (interest) {
        ready_remove(interest);
        interest->requeued_scan = scan;   /* a wake-up during this scan queues it for the next one */
    }
    spinlock_release_restore(&instance->ready_lock, flags);
    return interest;
}

/* After a report: one-shot interests are disabled, level-triggered ones (and undelivered ones) go back to the tail. */
static void ready_settle(epoll_interest_t *interest, int delivered) {
    uint64_t flags = spinlock_acquire_save(&interest->instance->ready_lock);
    if (delivered && (interest->events & EPOLLONESHOT)) interest->disabled = 1;
    else if ((!delivered || !(interest->events & EPOLLET)) && !interest->ready) ready_append(interest);
    spinlock_release_restore(&interest->instance->ready_lock, flags);
}

/* One pass over the ready list (Linux ep_send_events), under the instance mutex. */
static int64_t epoll_scan(epoll_instance_t *instance, const epoll_wait_request_t *request) {
    int64_t ready = 0;
    uint64_t scan = ++instance->scan;
    epoll_interest_t *interest;
    while (ready < request->maximum && (interest = ready_take(instance, scan))) {
        uint32_t reported = interest->disabled ? 0 : interest_ready_events(interest);
        if (!reported) continue;
        struct epoll_event event = { .events = reported, .data = interest->data };
        if (copy_to_user(request->events_address + (uint64_t)ready * sizeof(event), &event, sizeof(event)) < 0) {
            ready_settle(interest, 0);   /* stays pending, like Linux */
            return ready ? ready : -EFAULT;
        }
        ready++;
        ready_settle(interest, 1);
    }
    return ready;
}

static int instance_has_ready(void *context) {
    return __atomic_load_n(&((epoll_instance_t *)context)->ready_first, __ATOMIC_ACQUIRE) != NULL;
}

static int64_t epoll_collect(epoll_instance_t *instance, const epoll_wait_request_t *request) {
    for (;;) {
        sleep_lock_acquire(&instance->mutex);
        int64_t ready = epoll_scan(instance, request);
        sleep_lock_release(&instance->mutex);
        if (ready) return ready;
        if (request->deadline && tick_count >= request->deadline) return 0;
        if (instance_has_ready(instance)) continue;
        if (linux_wait_queue_sleep_unless(&instance->waiters, request->deadline, instance_has_ready, instance) == WAIT_INTERRUPTED)
            return -EINTR;
    }
}

static int64_t epoll_wait_until(int64_t epoll_fd, uint64_t events_address, int64_t maximum, uint64_t deadline) {
    if (maximum <= 0 || maximum > EPOLL_MAX_EVENTS) return -EINVAL;
    if (!user_range_valid(events_address, (uint64_t)maximum * sizeof(struct epoll_event))) return -EFAULT;
    int64_t error = 0;
    open_file_t *file = epoll_file_from_fd(epoll_fd, &error);
    if (!file) return error;
    int64_t ready = epoll_collect(file->private_data, &(epoll_wait_request_t){ events_address, maximum, deadline });
    open_file_release(file);
    return ready;
}

static uint64_t epoll_deadline(int64_t timeout) {
    if ((int32_t)timeout == 0) return tick_count;
    return deadline_from_milliseconds((int32_t)timeout);
}

static int64_t sys_epoll_wait(int64_t epoll_fd, uint64_t events, int64_t maximum, int64_t timeout) {
    return epoll_wait_until(epoll_fd, events, maximum, epoll_deadline(timeout));
}

static int64_t sys_epoll_pwait(int64_t epoll_fd, uint64_t events, int64_t maximum, int64_t timeout,
                               uint64_t mask, uint64_t mask_size) {
    int result = signal_mask_apply_temporary(mask, mask_size);
    if (result < 0) return result;
    int64_t ready = epoll_wait_until(epoll_fd, events, maximum, epoll_deadline(timeout));
    signal_mask_finish_temporary(ready);
    return ready;
}

static int64_t sys_epoll_pwait2(int64_t epoll_fd, uint64_t events, int64_t maximum, uint64_t timeout_address,
                                uint64_t mask, uint64_t mask_size) {
    uint64_t deadline;
    int result = deadline_from_user_timespec(timeout_address, &deadline);
    if (result < 0) return result;
    result = signal_mask_apply_temporary(mask, mask_size);
    if (result < 0) return result;
    int64_t ready = epoll_wait_until(epoll_fd, events, maximum, deadline);
    signal_mask_finish_temporary(ready);
    return ready;
}

void linux_register_poll_syscalls(syscall_fn_t *table) {
    SYSCALL(table, 7,   sys_poll);
    SYSCALL(table, 23,  sys_select);
    SYSCALL(table, 213, sys_epoll_create);
    SYSCALL(table, 232, sys_epoll_wait);
    SYSCALL(table, 233, sys_epoll_ctl);
    SYSCALL(table, 270, sys_pselect6);
    SYSCALL(table, 271, sys_ppoll);
    SYSCALL(table, 281, sys_epoll_pwait);
    SYSCALL(table, 291, sys_epoll_create1);
    SYSCALL(table, 441, sys_epoll_pwait2);
}
