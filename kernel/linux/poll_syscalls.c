#include "task.h"
#include "../../kernel/mm/heap.h"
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
#define EPOLL_CLOEXEC               O_CLOEXEC
#define POLL_DESCRIPTORS_MAXIMUM    (FD_MAX * 4)   /* stands in for RLIMIT_NOFILE */
#define POLL_STACK_DESCRIPTORS      16             /* typical poll sets stay on the stack, larger ones use the heap */
#define SELECT_SET_WORDS            (FD_MAX / BITS_PER_WORD)

static int file_ready_mask(open_file_t *file) {
    return file->operations->poll ? file->operations->poll(file) : (POLLIN | POLLOUT);
}

/* Earliest of the deadline and every file's next_event_tick (0 = none). */
static uint64_t earliest_tick(uint64_t current, uint64_t candidate) {
    if (!candidate) return current;
    return (!current || candidate < current) ? candidate : current;
}

static uint64_t file_next_event(open_file_t *file) {
    return file->operations->next_event_tick ? file->operations->next_event_tick(file) : 0;
}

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
static int apply_temporary_mask(uint64_t mask_address, uint64_t mask_size) {
    if (!mask_address) return 0;
    if (mask_size != sizeof(uint64_t)) return -EINVAL;
    uint64_t mask;
    if (get_user(mask, mask_address) < 0) return -EFAULT;
    linux_thread_t *self = linux_current_thread();
    self->saved_blocked_signals = self->blocked_signals;
    self->restore_saved_mask    = 1;
    self->blocked_signals = mask & ~((1ULL << (SIGKILL - 1)) | (1ULL << (SIGSTOP - 1)));
    return 0;
}

/* Keeps the temporary mask only when a signal is about to be delivered. */
static void finish_temporary_mask(int64_t result) {
    linux_thread_t *self = linux_current_thread();
    if (!self->restore_saved_mask || result == -EINTR) return;
    self->blocked_signals    = self->saved_blocked_signals;
    self->restore_saved_mask = 0;
}

/* ── poll ────────────────────────────────────────────────────────────── */

static int64_t do_poll(struct pollfd *descriptors, uint64_t count, uint64_t deadline) {
    fd_table_t *table = linux_current_process()->files;
    for (;;) {
        int64_t ready = 0;
        uint64_t wake_tick = deadline;
        for (uint64_t index = 0; index < count; index++) {
            struct pollfd *entry = &descriptors[index];
            entry->revents = 0;
            if (entry->fd < 0) continue;
            open_file_t *file = fd_get(table, entry->fd);
            int mask = file ? file_ready_mask(file) : POLLNVAL;
            if (mask & POLLIN)  mask |= POLLRDNORM;
            if (mask & POLLOUT) mask |= POLLWRNORM;
            entry->revents = (int16_t)(mask & (entry->events | POLL_ALWAYS_REPORTED));
            if (entry->revents) ready++;
            else wake_tick = earliest_tick(wake_tick, file_next_event(file));
        }
        if (ready) return ready;
        if (deadline && tick_count >= deadline) return 0;
        if (linux_io_wait(wake_tick) == WAIT_INTERRUPTED) return -EINTR;
    }
}

/* Like Linux do_sys_poll: one copy in, and every revents is written back, even after -EINTR. */
static int64_t poll_with_deadline(uint64_t descriptors_address, uint64_t count, uint64_t deadline) {
    if (count > POLL_DESCRIPTORS_MAXIMUM) return -EINVAL;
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
    result = apply_temporary_mask(mask, mask_size);
    if (result < 0) return result;
    int64_t ready = poll_with_deadline(descriptors, count, deadline);
    finish_temporary_mask(ready);
    return ready;
}

/* ── select ──────────────────────────────────────────────────────────── */

static int bit_test(const uint64_t *set, int index) { return set && (set[index / BITS_PER_WORD] >> (index % BITS_PER_WORD)) & 1; }
static void bit_set(uint64_t *set, int index)       { set[index / BITS_PER_WORD] |= 1ULL << (index % BITS_PER_WORD); }

/* Linux core_sys_select: count is clamped to the descriptor table size, each set is copied in and out once. */
static int64_t do_select(int count, const uint64_t set_addresses[3], uint64_t deadline) {
    if (count < 0) return -EINVAL;
    if (count > FD_MAX) count = FD_MAX;
    uint64_t set_bytes = (uint64_t)((count + BITS_PER_WORD - 1) / BITS_PER_WORD) * sizeof(uint64_t);
    uint64_t set_storage[3][SELECT_SET_WORDS];
    uint64_t *sets[3];
    static const int events[3] = { SELECT_READ_EVENTS, SELECT_WRITE_EVENTS, SELECT_EXCEPT_EVENTS };
    for (int kind = 0; kind < 3; kind++) {
        sets[kind] = set_addresses[kind] ? set_storage[kind] : NULL;
        if (sets[kind] && copy_from_user(sets[kind], set_addresses[kind], set_bytes) < 0) return -EFAULT;
    }

    struct pollfd *descriptors = kmalloc((uint64_t)(count ? count : 1) * sizeof(struct pollfd));
    if (!descriptors) return -ENOMEM;
    uint64_t used = 0;
    for (int fd = 0; fd < count; fd++) {
        int16_t wanted = 0;
        for (int kind = 0; kind < 3; kind++) if (bit_test(sets[kind], fd)) wanted |= (int16_t)events[kind];
        if (!wanted) continue;
        if (!fd_get(linux_current_process()->files, fd)) { kfree(descriptors); return -EBADF; }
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
    result = apply_temporary_mask(mask_pair[0], mask_pair[1]);
    if (result < 0) return result;
    const uint64_t set_addresses[3] = { read_set, write_set, except_set };
    int64_t ready = do_select((int)count, set_addresses, deadline);
    finish_temporary_mask(ready);
    return ready;
}

/* ── epoll ───────────────────────────────────────────────────────────── */

typedef struct epoll_interest {
    int                     fd;
    open_file_t            *file;           /* not referenced: the last release of the file removes the interest */
    uint32_t                events;
    uint64_t                data;
    uint64_t                reported_sequence;   /* EPOLLET: I/O sequence of the last report */
    int                     disabled;       /* EPOLLONESHOT fired */
    struct epoll_interest  *next;
} epoll_interest_t;

typedef struct epoll_instance {
    epoll_interest_t       *interests;
    struct epoll_instance  *next;           /* every instance, for epoll_forget_file */
} epoll_instance_t;

static epoll_instance_t *instances;

static void interest_free(epoll_interest_t *interest) {
    interest->file->epoll_watchers--;
    kfree(interest);
}

void epoll_forget_file(open_file_t *file) {
    for (epoll_instance_t *instance = instances; instance && file->epoll_watchers; instance = instance->next)
        for (epoll_interest_t **link = &instance->interests; *link; ) {
            epoll_interest_t *interest = *link;
            if (interest->file != file) { link = &interest->next; continue; }
            *link = interest->next;
            interest_free(interest);
        }
}

/* Ready events of one interest, honouring EPOLLET and EPOLLONESHOT; consume = report them now. */
static uint32_t interest_events(epoll_interest_t *interest, int consume) {
    if (interest->disabled) return 0;
    int mask = file_ready_mask(interest->file);
    uint32_t reported = (uint32_t)mask & (interest->events | POLLERR | POLLHUP);
    if (interest->events & EPOLLET) {   /* edge: ready, and some I/O happened since the last report */
        uint64_t sequence = linux_io_sequence();
        if (sequence == interest->reported_sequence) reported = 0;
        else if (consume && reported) interest->reported_sequence = sequence;
    }
    if (consume && reported && (interest->events & EPOLLONESHOT)) interest->disabled = 1;
    return reported;
}

static int epoll_file_poll(open_file_t *file) {
    epoll_instance_t *instance = file->private_data;
    for (epoll_interest_t *interest = instance->interests; interest; interest = interest->next)
        if (interest_events(interest, 0)) return POLLIN;
    return 0;
}

static uint64_t epoll_file_next_event(open_file_t *file) {
    epoll_instance_t *instance = file->private_data;
    uint64_t wake_tick = 0;
    for (epoll_interest_t *interest = instance->interests; interest; interest = interest->next)
        wake_tick = earliest_tick(wake_tick, file_next_event(interest->file));
    return wake_tick;
}

static void epoll_file_release(open_file_t *file) {
    epoll_instance_t *instance = file->private_data;
    epoll_instance_t **link = &instances;
    while (*link != instance) link = &(*link)->next;
    *link = instance->next;
    while (instance->interests) {
        epoll_interest_t *interest = instance->interests;
        instance->interests = interest->next;
        interest_free(interest);
    }
    kfree(instance);
}

static const file_operations_t epoll_operations = {
    .poll = epoll_file_poll, .next_event_tick = epoll_file_next_event, .release = epoll_file_release,
};

static int64_t sys_epoll_create1(uint64_t flags) {
    if (flags & ~(uint64_t)EPOLL_CLOEXEC) return -EINVAL;
    epoll_instance_t *instance = kmalloc(sizeof(epoll_instance_t));
    open_file_t *file = open_file_create(&epoll_operations, O_RDWR, 0);
    if (!instance || !file) { kfree(instance); kfree(file); return -ENOMEM; }
    instance->interests = NULL;
    instance->next      = instances;
    instances           = instance;
    file->private_data  = instance;
    return fd_install(linux_current_process()->files, file, 0, (flags & EPOLL_CLOEXEC) != 0);
}

static int64_t sys_epoll_create(int64_t size) { return size <= 0 ? -EINVAL : sys_epoll_create1(0); }

/* The epoll file behind fd with a reference (epoll_wait sleeps), or NULL with *error set. */
static open_file_t *epoll_file_from_fd(int64_t fd, int64_t *error) {
    open_file_t *file = fd_get_reference(linux_current_process()->files, (int)fd);
    if (!file) { *error = -EBADF; return NULL; }
    if (file->operations == &epoll_operations) return file;
    open_file_release(file);
    *error = -EINVAL;
    return NULL;
}

/* Linux ep_loop_check: adding target must not close a cycle or nest more than EPOLL_MAX_NESTS levels. */
static int epoll_nesting_too_deep(const epoll_instance_t *target, const epoll_instance_t *instance, int depth) {
    if (target == instance || depth > EPOLL_MAX_NESTS) return 1;
    for (const epoll_interest_t *interest = target->interests; interest; interest = interest->next)
        if (interest->file->operations == &epoll_operations &&
            epoll_nesting_too_deep(interest->file->private_data, instance, depth + 1))
            return 1;
    return 0;
}

static int interest_add(epoll_instance_t *instance, int fd, open_file_t *target, const struct epoll_event *event) {
    if (target->operations == &epoll_operations && epoll_nesting_too_deep(target->private_data, instance, 1))
        return -ELOOP;
    epoll_interest_t *interest = kmalloc(sizeof(epoll_interest_t));
    if (!interest) return -ENOMEM;
    *interest = (epoll_interest_t){ .fd = fd, .file = target, .events = event->events, .data = event->data,
                                    .reported_sequence = linux_io_sequence() - 1, .next = instance->interests };
    instance->interests = interest;
    target->epoll_watchers++;
    linux_io_notify();
    return 0;
}

static int64_t epoll_control(epoll_instance_t *instance, uint64_t operation, int fd, const struct epoll_event *event) {
    open_file_t *target = fd_get(linux_current_process()->files, fd);
    if (!target) return -EBADF;
    if (target->private_data == instance) return -EINVAL;
    epoll_interest_t **link = &instance->interests;
    while (*link && ((*link)->fd != fd || (*link)->file != target)) link = &(*link)->next;
    switch (operation) {
    case EPOLL_CTL_ADD:
        return *link ? -EEXIST : interest_add(instance, fd, target, event);
    case EPOLL_CTL_MOD:
        if (!*link) return -ENOENT;
        (*link)->events            = event->events;
        (*link)->data              = event->data;
        (*link)->disabled          = 0;
        (*link)->reported_sequence = linux_io_sequence() - 1;
        linux_io_notify();
        return 0;
    case EPOLL_CTL_DEL: {
        if (!*link) return -ENOENT;
        epoll_interest_t *interest = *link;
        *link = interest->next;
        interest_free(interest);
        return 0;
    }
    default:
        return -EINVAL;
    }
}

static int64_t sys_epoll_ctl(int64_t epoll_fd, uint64_t operation, int64_t fd, uint64_t event_address) {
    struct epoll_event event = { 0 };
    if (operation != EPOLL_CTL_DEL && copy_from_user(&event, event_address, sizeof(event)) < 0) return -EFAULT;
    int64_t error = 0;
    open_file_t *file = epoll_file_from_fd(epoll_fd, &error);
    if (!file) return error;
    int64_t result = epoll_control(file->private_data, operation, (int)fd, &event);
    open_file_release(file);
    return result;
}

typedef struct epoll_wait_request {
    uint64_t events_address;
    int64_t  maximum;
    uint64_t deadline;
} epoll_wait_request_t;

/* Like Linux, an event that cannot be copied out stays pending; earlier events are still reported. */
static int64_t epoll_collect(epoll_instance_t *instance, const epoll_wait_request_t *request) {
    for (;;) {
        int64_t ready = 0;
        uint64_t wake_tick = request->deadline;
        for (epoll_interest_t *interest = instance->interests; interest && ready < request->maximum; interest = interest->next) {
            uint32_t reported = interest_events(interest, 0);
            if (!reported) { wake_tick = earliest_tick(wake_tick, file_next_event(interest->file)); continue; }
            struct epoll_event event = { .events = reported, .data = interest->data };
            if (copy_to_user(request->events_address + (uint64_t)ready * sizeof(event), &event, sizeof(event)) < 0)
                return ready ? ready : -EFAULT;
            interest_events(interest, 1);
            ready++;
        }
        if (ready) return ready;
        if (request->deadline && tick_count >= request->deadline) return 0;
        if (linux_io_wait(wake_tick) == WAIT_INTERRUPTED) return -EINTR;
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
    int result = apply_temporary_mask(mask, mask_size);
    if (result < 0) return result;
    int64_t ready = epoll_wait_until(epoll_fd, events, maximum, epoll_deadline(timeout));
    finish_temporary_mask(ready);
    return ready;
}

static int64_t sys_epoll_pwait2(int64_t epoll_fd, uint64_t events, int64_t maximum, uint64_t timeout_address,
                                uint64_t mask, uint64_t mask_size) {
    uint64_t deadline;
    int result = deadline_from_user_timespec(timeout_address, &deadline);
    if (result < 0) return result;
    result = apply_temporary_mask(mask, mask_size);
    if (result < 0) return result;
    int64_t ready = epoll_wait_until(epoll_fd, events, maximum, deadline);
    finish_temporary_mask(ready);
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
