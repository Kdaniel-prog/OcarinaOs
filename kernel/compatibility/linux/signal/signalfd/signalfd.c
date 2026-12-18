/* kernel/compatibility/linux/signal/signalfd/signalfd.c — signalfd(2): pending signals read as a file, like Linux fs/signalfd.c. */
#include "signalfd.h"
#include "compatibility/linux/process/process_lock.h"
#include "mm/heap/heap.h"
#include <stddef.h>

#define SFD_CLOEXEC          O_CLOEXEC
#define SFD_NONBLOCK         O_NONBLOCK
#define SIGNAL_BIT(signal)   (1ULL << ((signal) - 1))
#define UNBLOCKABLE_SIGNALS  (SIGNAL_BIT(SIGKILL) | SIGNAL_BIT(SIGSTOP))

/* Linux struct signalfd_siginfo (include/uapi/linux/signalfd.h). */
typedef struct {
    uint32_t ssi_signo;
    int32_t  ssi_errno;
    int32_t  ssi_code;
    uint32_t ssi_pid;
    uint32_t ssi_uid;
    int32_t  ssi_fd;
    uint32_t ssi_tid;
    uint32_t ssi_band;
    uint32_t ssi_overrun;
    uint32_t ssi_trapno;
    int32_t  ssi_status;
    int32_t  ssi_int;
    uint64_t ssi_ptr;
    uint64_t ssi_utime;
    uint64_t ssi_stime;
    uint64_t ssi_addr;
    uint16_t ssi_addr_lsb;
    uint16_t padding_after_lsb;
    int32_t  ssi_syscall;
    uint64_t ssi_call_addr;
    uint32_t ssi_arch;
    uint8_t  padding[28];
} signalfd_siginfo_t;

_Static_assert(sizeof(signalfd_siginfo_t) == 128, "Linux struct signalfd_siginfo");

/* Sits on the list of the last process that read or polled it, under the process lock; see docs/kernel/linux-abi.md#signalfd. */
typedef struct signalfd {
    uint64_t            mask;
    linux_wait_queue_t  queue;
    linux_process_t    *owner;
    struct signalfd    *owner_next, *owner_previous;
} signalfd_t;

static void signalfd_detach(signalfd_t *context) {
    if (!context->owner) return;
    if (context->owner_previous) context->owner_previous->owner_next = context->owner_next;
    else context->owner->signalfds = context->owner_next;
    if (context->owner_next) context->owner_next->owner_previous = context->owner_previous;
    context->owner = NULL;
    context->owner_next = context->owner_previous = NULL;
}

static void signalfd_attach(signalfd_t *context, linux_process_t *process) {
    process_lock_acquire();
    if (context->owner != process) {
        signalfd_detach(context);
        context->owner = process;
        context->owner_next = process->signalfds;
        if (process->signalfds) process->signalfds->owner_previous = context;
        process->signalfds = context;
    }
    process_lock_release();
}

void signalfd_notify(linux_process_t *process, int signal) {
    for (signalfd_t *context = process->signalfds; context; context = context->owner_next)
        if (context->mask & SIGNAL_BIT(signal)) linux_wait_queue_wake(&context->queue, POLLIN);
}

void signalfd_process_released(linux_process_t *process) {
    process_lock_acquire();
    while (process->signalfds) signalfd_detach(process->signalfds);
    process_lock_release();
}

static int signalfd_poll(open_file_t *file, poll_table_t *table) {
    signalfd_t *context = file->private_data;
    linux_thread_t *thread = linux_current_thread();
    signalfd_attach(context, thread->process);
    poll_wait(table, &context->queue);
    return (thread->pending.mask | thread->process->shared_pending.mask) & context->mask ? POLLIN : 0;
}

/* The fields Linux signalfd_copyinfo fills for each siginfo layout. */
static void signalfd_fill(signalfd_siginfo_t *record, int signal, const signal_information_t *information) {
    memory_set(record, 0, sizeof(*record));
    record->ssi_signo = (uint32_t)signal;
    record->ssi_code  = information->code;
    record->ssi_pid   = (uint32_t)information->sender_pid;
    record->ssi_uid   = information->sender_uid;
    record->ssi_addr  = information->address;
    if (signal == SIGCHLD && information->code > 0) record->ssi_status = information->status;
    record->ssi_int = (int32_t)information->value;
    record->ssi_ptr = information->value;
}

/* Waits for the first signal unless the file is non-blocking, then takes as many as fit without waiting again. */
static int64_t signalfd_read(open_file_t *file, void *buffer, uint64_t count) {
    signalfd_t *context = file->private_data;
    uint64_t capacity = count / sizeof(signalfd_siginfo_t);
    if (!capacity) return -EINVAL;
    linux_thread_t *thread = linux_current_thread();
    signalfd_siginfo_t *records = buffer;
    uint64_t taken = 0;
    while (taken < capacity) {
        signal_information_t information;
        int signal = signal_dequeue(thread, context->mask, &information);
        if (signal) { signalfd_fill(&records[taken++], signal, &information); continue; }
        if (taken) break;
        int result = file_wait_ready(file, POLLIN);
        if (result < 0) return result;
    }
    return (int64_t)(taken * sizeof(signalfd_siginfo_t));
}

/* A lock-free sender may have left the queue on the deferred wake-up list, so it is taken off before the free. */
static void signalfd_release(open_file_t *file) {
    signalfd_t *context = file->private_data;
    process_lock_acquire();
    signalfd_detach(context);
    process_lock_release();
    linux_wait_queue_destroy(&context->queue);
    kfree(context);
}

static const file_operations_t signalfd_operations = {
    .read = signalfd_read, .poll = signalfd_poll, .release = signalfd_release, .lock_free = 1, .release_lock_free = 1,
};

/* A signalfd's descriptor gets the new mask, which senders read under the process lock. */
static int64_t signalfd_mask_change(int fd, uint64_t mask) {
    open_file_t *file = fd_get_call_reference(fd);
    if (!file) return -EBADF;
    int64_t result = -EINVAL;
    if (file->operations == &signalfd_operations) {
        signalfd_t *context = file->private_data;
        __atomic_store_n(&context->mask, mask, __ATOMIC_RELAXED);
        linux_wait_queue_wake(&context->queue, POLLIN);
        result = fd;
    }
    open_file_release(file);
    return result;
}

/* fd -1 makes a new signalfd; a signalfd's fd gets the new mask (Linux do_signalfd4). */
static int64_t sys_signalfd4(int64_t fd_argument, uint64_t mask_address, uint64_t mask_size, uint64_t flags_argument) {
    int fd = (int)fd_argument;   /* Linux takes int fd and int flags: the upper register halves are ignored */
    uint32_t flags = (uint32_t)flags_argument;
    if ((flags & ~(uint32_t)(SFD_CLOEXEC | SFD_NONBLOCK)) || mask_size != sizeof(uint64_t)) return -EINVAL;
    uint64_t mask;
    if (get_user(mask, mask_address) < 0) return -EFAULT;
    mask &= ~UNBLOCKABLE_SIGNALS;
    if (fd != -1) return signalfd_mask_change(fd, mask);
    signalfd_t *context = kmalloc(sizeof(signalfd_t));
    open_file_t *file = open_file_create(&signalfd_operations, O_RDWR | (flags & SFD_NONBLOCK), 0);
    if (!context || !file) { kfree(context); kfree(file); return -ENOMEM; }
    memory_set(context, 0, sizeof(*context));
    context->mask = mask;
    signalfd_attach(context, linux_current_process());
    file->private_data = context;
    return fd_install_current(file, (flags & SFD_CLOEXEC) != 0);
}

static int64_t sys_signalfd(int64_t fd, uint64_t mask_address, uint64_t mask_size) {
    return sys_signalfd4(fd, mask_address, mask_size, 0);
}

void linux_register_signalfd_syscalls(syscall_fn_t *table) {
    SYSCALL(table, 282, sys_signalfd);
    SYSCALL(table, 289, sys_signalfd4);
}
