/* kernel/compatibility/linux/io_uring/io_uring.c — io_uring rings, completions, task work and syscalls (Linux io_uring/); see docs/kernel/linux-abi.md. */
#include "io_uring_private.h"
#include "mm/heap/heap.h"
#include "mm/physical/pmm.h"
#include "mm/virtual/vmm.h"
#include "mm/virtual/user_memory.h"
#include "sched/timer.h"
#include "sched/kernel_lock.h"
#include "lib/data_structures/balanced_tree.h"
#include "hal/platform/time/system_timer.h"
#include <stddef.h>

#define RING_ENTRIES_MAX        32768                    /* IORING_MAX_ENTRIES */
#define COMPLETION_ENTRIES_MAX  (2 * RING_ENTRIES_MAX)   /* IORING_MAX_CQ_ENTRIES */
#define OVERFLOW_ENTRIES_MAX    4096    /* beyond this a CQE is dropped and counted, as when Linux cannot allocate one */
#define SUPPORTED_ENTER_FLAGS   (IORING_ENTER_GETEVENTS | IORING_ENTER_SQ_WAKEUP | IORING_ENTER_SQ_WAIT | IORING_ENTER_EXT_ARG)
#define SUPPORTED_SETUP_FLAGS   (IORING_SETUP_CQSIZE | IORING_SETUP_CLAMP | IORING_SETUP_SUBMIT_ALL | IORING_SETUP_COOP_TASKRUN | \
                                 IORING_SETUP_TASKRUN_FLAG | IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN |       \
                                 IORING_SETUP_NO_SQARRAY)
#define RING_FEATURES           (IORING_FEAT_SINGLE_MMAP | IORING_FEAT_NODROP | IORING_FEAT_SUBMIT_STABLE | IORING_FEAT_RW_CUR_POS | \
                                 IORING_FEAT_FAST_POLL | IORING_FEAT_POLL_32BITS | IORING_FEAT_EXT_ARG | IORING_FEAT_RSRC_TAGS |     \
                                 IORING_FEAT_CQE_SKIP | IORING_FEAT_LINKED_FILE)

static const file_operations_t ring_file_operations;

int io_uring_is_ring_file(const open_file_t *file) { return file->operations == &ring_file_operations; }

/* ── Ring memory ─────────────────────────────────────────────────────── */

static uint32_t round_up_power_of_two(uint32_t value) {
    uint32_t power = 1;
    while (power < value) power <<= 1;
    return power;
}

static uint64_t page_count(uint64_t bytes) { return (bytes + USER_PAGE_SIZE - 1) / USER_PAGE_SIZE; }

static uint64_t completions_end(uint32_t completion_entries) {
    return offsetof(io_uring_shared_t, completions) + (uint64_t)completion_entries * sizeof(struct io_uring_cqe);
}

/* Like Linux, the SQ index array follows the CQEs on its own cache line. */
static uint64_t submission_array_offset(uint32_t completion_entries) {
    return (completions_end(completion_entries) + CACHE_LINE_SIZE - 1) & ~(uint64_t)(CACHE_LINE_SIZE - 1);
}

/* Page behind page_index with a reference for the mapping: the shared rings first, then the SQE array. */
static uint64_t ring_memory_page(vnode_t *vnode, uint64_t page_index) {
    io_uring_ring_t *ring = vnode->private;
    uint64_t physical = 0;
    if (page_index < ring->shared_pages) physical = ring->shared_physical + page_index * USER_PAGE_SIZE;
    else if (page_index - ring->shared_pages < ring->entries_pages)
        physical = ring->entries_physical + (page_index - ring->shared_pages) * USER_PAGE_SIZE;
    return physical && pmm_page_reference(physical) ? physical : 0;
}

/* IORING_OFF_SQ_RING and IORING_OFF_CQ_RING map the shared rings (IORING_FEAT_SINGLE_MMAP), IORING_OFF_SQES the entries. */
static vnode_t *ring_mmap_redirect(open_file_t *file, uint64_t *offset, uint64_t length, int *error) {
    (void)length;
    io_uring_ring_t *ring = file->private_data;
    switch (*offset & IORING_OFF_MMAP_MASK) {
    case IORING_OFF_SQ_RING:
    case IORING_OFF_CQ_RING: *offset = 0; break;
    case IORING_OFF_SQES:    *offset = ring->shared_pages * USER_PAGE_SIZE; break;
    default:                 *error = -EINVAL; return NULL;
    }
    vnode_retain(&ring->memory_node);
    return &ring->memory_node;
}

static void ring_memory_free(io_uring_ring_t *ring) {
    if (ring->shared_physical) pmm_free_contiguous((void *)(uintptr_t)ring->shared_physical, ring->shared_pages);
    if (ring->entries_physical) pmm_free_contiguous((void *)(uintptr_t)ring->entries_physical, ring->entries_pages);
    kfree(ring);
}

/* Mappings reference the node and each page, so the ring memory outlives the file until the last munmap. */
static void ring_memory_release(vnode_t *vnode) {
    if (vnode_release_finish(vnode)) ring_memory_free(vnode->private);
}

static vnode_ops_t ring_memory_operations = {
    .release = ring_memory_release, .mmap_redirect = ring_mmap_redirect, .page = ring_memory_page,
};

static int ring_memory_allocate(io_uring_ring_t *ring) {
    uint64_t shared_bytes = (ring->setup_flags & IORING_SETUP_NO_SQARRAY) ? completions_end(ring->completion_entry_count)
        : submission_array_offset(ring->completion_entry_count) + (uint64_t)ring->submission_entry_count * sizeof(uint32_t);
    ring->shared_pages     = page_count(shared_bytes);
    ring->entries_pages    = page_count((uint64_t)ring->submission_entry_count * sizeof(struct io_uring_sqe));
    ring->shared_physical  = (uint64_t)(uintptr_t)pmm_alloc_contiguous(ring->shared_pages);
    ring->entries_physical = (uint64_t)(uintptr_t)pmm_alloc_contiguous(ring->entries_pages);
    if (!ring->shared_physical || !ring->entries_physical) return -ENOMEM;
    ring->shared             = phys_to_virt(ring->shared_physical);
    ring->submission_entries = phys_to_virt(ring->entries_physical);
    memory_set(ring->shared, 0, ring->shared_pages * USER_PAGE_SIZE);
    memory_set(ring->submission_entries, 0, ring->entries_pages * USER_PAGE_SIZE);
    if (!(ring->setup_flags & IORING_SETUP_NO_SQARRAY))
        ring->submission_array = (uint32_t *)((uint8_t *)ring->shared + submission_array_offset(ring->completion_entry_count));
    return 0;
}

/* ── Completions ─────────────────────────────────────────────────────── */

static uint32_t completion_ready_count(const io_uring_ring_t *ring) {
    return ring->completion_tail - __atomic_load_n(&ring->shared->completion_head, __ATOMIC_ACQUIRE);
}

static int completion_write(io_uring_ring_t *ring, const struct io_uring_cqe *completion) {
    if (completion_ready_count(ring) >= ring->completion_entry_count) return 0;
    ring->shared->completions[ring->completion_tail & (ring->completion_entry_count - 1)] = *completion;
    ring->completion_tail++;
    __atomic_store_n(&ring->shared->completion_tail, ring->completion_tail, __ATOMIC_RELEASE);
    return 1;
}

static void overflow_append(io_uring_ring_t *ring, const struct io_uring_cqe *completion) {
    io_uring_overflow_t *overflow = ring->overflow_count < OVERFLOW_ENTRIES_MAX ? kmalloc(sizeof(io_uring_overflow_t)) : NULL;
    if (!overflow) { __atomic_fetch_add(&ring->shared->completion_overflow, 1, __ATOMIC_RELAXED); return; }
    *overflow = (io_uring_overflow_t){ .completion = *completion };
    if (ring->overflow_last) ring->overflow_last->next = overflow;
    else ring->overflow_first = overflow;
    ring->overflow_last = overflow;
    ring->overflow_count++;
    __atomic_fetch_or(&ring->shared->submission_flags, IORING_SQ_CQ_OVERFLOW, __ATOMIC_RELEASE);
}

/* A full ring keeps CQEs on the overflow list (IORING_FEAT_NODROP); then the eventfd and counted timeouts. */
void io_uring_completion_post(io_uring_ring_t *ring, uint64_t user_data, int32_t result, uint32_t flags) {
    struct io_uring_cqe completion = { .user_data = user_data, .res = result, .flags = flags };
    if (ring->overflow_first || !completion_write(ring, &completion)) overflow_append(ring, &completion);
    ring->counted_completions++;
    uint32_t completion_flags = __atomic_load_n(&ring->shared->completion_flags, __ATOMIC_RELAXED);
    int signal = ring->eventfd && !(completion_flags & IORING_CQ_EVENTFD_DISABLED) && (!ring->eventfd_async || ring->worker_completion);
    if (signal) eventfd_signal(ring->eventfd);
    linux_wait_queue_wake(&ring->waiters, POLLIN);
    io_uring_timeouts_flush(ring);
}

static void overflow_flush(io_uring_ring_t *ring) {
    while (ring->overflow_first && completion_write(ring, &ring->overflow_first->completion)) {
        io_uring_overflow_t *flushed = ring->overflow_first;
        ring->overflow_first = flushed->next;
        if (!ring->overflow_first) ring->overflow_last = NULL;
        ring->overflow_count--;
        kfree(flushed);
    }
    if (!ring->overflow_first) __atomic_fetch_and(&ring->shared->submission_flags, ~IORING_SQ_CQ_OVERFLOW, __ATOMIC_RELEASE);
}

/* ── Task work ───────────────────────────────────────────────────────── */

static io_uring_task_t *task_of(linux_process_t *process) { return process ? process->io_uring_task : NULL; }

int io_uring_task_work_pending(const linux_process_t *process) {
    return process->io_uring_task && process->io_uring_task->ready_first;
}

/* Puts the request on its process's ready list and wakes io_uring_enter; liburing enters on IORING_SQ_TASKRUN. */
void io_uring_request_ready(io_uring_request_t *request) {
    if (request->ready) return;
    io_uring_task_t *task = request->task;
    request->ready          = 1;
    request->ready_next     = NULL;
    request->ready_previous = task->ready_last;
    if (task->ready_last) task->ready_last->ready_next = request;
    else task->ready_first = request;
    task->ready_last = request;
    io_uring_ring_t *ring = request->ring;
    if (ring->setup_flags & IORING_SETUP_TASKRUN_FLAG)
        __atomic_fetch_or(&ring->shared->submission_flags, IORING_SQ_TASKRUN, __ATOMIC_RELEASE);
    linux_wait_queue_wake(&ring->waiters, POLLIN);
}

void io_uring_ready_remove(io_uring_request_t *request) {
    io_uring_task_t *task = request->task;
    if (request->ready_previous) request->ready_previous->ready_next = request->ready_next;
    else task->ready_first = request->ready_next;
    if (request->ready_next) request->ready_next->ready_previous = request->ready_previous;
    else task->ready_last = request->ready_previous;
    request->ready = 0;
}

/* The ring file stays referenced while a request runs: closing the ring meanwhile cannot free it. */
void io_uring_task_run(linux_process_t *process) {
    io_uring_task_t *task = task_of(process);
    if (!task) return;
    for (io_uring_request_t *request; (request = task->ready_first); ) {
        io_uring_ready_remove(request);
        io_uring_ring_t *ring = request->ring;
        __atomic_fetch_and(&ring->shared->submission_flags, ~IORING_SQ_TASKRUN, __ATOMIC_RELEASE);
        open_file_t *ring_file = ring->file;
        open_file_retain(ring_file);
        io_uring_request_run(request);
        overflow_flush(ring);
        open_file_release(ring_file);
    }
}

/* The calling process's task, created at its first submission. */
io_uring_task_t *io_uring_task_current(void) {
    linux_process_t *process = linux_current_process();
    if (!process->io_uring_task) {
        process->io_uring_task = kmalloc(sizeof(io_uring_task_t));
        if (process->io_uring_task) memory_set(process->io_uring_task, 0, sizeof(io_uring_task_t));
    }
    return process->io_uring_task;
}

/* Requests are in submission order, so the first one never waits for another: completing it fails its chain. */
void io_uring_task_cancel(linux_process_t *process) {
    io_uring_task_t *task = task_of(process);
    if (!task) return;
    kernel_lock_acquire();   /* rings live under the kernel lock; only the process's own threads create the task */
    task->exiting = 1;
    while (task->requests_first) io_uring_request_complete(task->requests_first, -ECANCELED);
    process->io_uring_task = NULL;
    kfree(task);
    kernel_lock_release();
}

/* ── Waiting ─────────────────────────────────────────────────────────── */

typedef struct wait_arguments {
    uint64_t deadline_tick;      /* 0 = no timeout */
    uint64_t mask_address;       /* temporary sigmask, 0 = none */
    uint64_t mask_size;
} wait_arguments_t;

/* Plain io_uring_enter passes a sigset; IORING_ENTER_EXT_ARG passes struct io_uring_getevents_arg with a timeout. */
static int wait_arguments_import(uint64_t flags, uint64_t argument, uint64_t size, wait_arguments_t *wait) {
    *wait = (wait_arguments_t){ .mask_address = argument, .mask_size = size };
    if (!(flags & IORING_ENTER_EXT_ARG)) return 0;
    struct io_uring_getevents_arg extended;
    if (size != sizeof(extended)) return -EINVAL;
    if (copy_from_user(&extended, argument, sizeof(extended)) < 0) return -EFAULT;
    wait->mask_address = extended.sigmask;
    wait->mask_size    = extended.sigmask_sz;
    if (!extended.ts) return 0;
    struct timespec timeout;
    if (copy_from_user(&timeout, extended.ts, sizeof(timeout)) < 0) return -EFAULT;
    if (!linux_timespec_valid(&timeout)) return -EINVAL;
    wait->deadline_tick = linux_deadline_from_timespec(&timeout, CLOCK_MONOTONIC, 0);
    return 0;
}

static int task_has_ready(void) {
    io_uring_task_t *task = task_of(linux_current_process());
    return task && task->ready_first;
}

/* Sleeps on the ring's queue until minimum CQEs are ready (Linux io_cqring_wait): -ETIME or -EINTR only if none is. */
static int64_t ring_wait(io_uring_ring_t *ring, uint32_t minimum, const wait_arguments_t *wait) {
    int64_t result = signal_mask_apply_temporary(wait->mask_address, wait->mask_size);
    if (result) return result;
    if (minimum > ring->completion_entry_count) minimum = ring->completion_entry_count;
    for (;;) {
        io_uring_task_run(linux_current_process());
        overflow_flush(ring);
        if (completion_ready_count(ring) >= minimum) break;
        if (task_has_ready()) continue;
        if (wait->deadline_tick && tick_count >= wait->deadline_tick) { result = -ETIME; break; }
        if (linux_wait_queue_sleep(&ring->waiters, wait->deadline_tick) == WAIT_INTERRUPTED) { result = -EINTR; break; }
    }
    if (result && completion_ready_count(ring)) result = 0;
    signal_mask_finish_temporary(result);
    return result;
}

/* ── The ring file ───────────────────────────────────────────────────── */

/* Readable when CQEs, overflowed CQEs or the caller's woken requests wait; writable while the SQ has room. */
static int ring_file_poll(open_file_t *file, poll_table_t *table) {
    io_uring_ring_t *ring = file->private_data;
    poll_wait(table, &ring->waiters);
    uint32_t queued = __atomic_load_n(&ring->shared->submission_tail, __ATOMIC_ACQUIRE) - ring->submission_head;
    int mask = queued < ring->submission_entry_count ? POLLOUT : 0;
    if (completion_ready_count(ring) || ring->overflow_first || task_has_ready()) mask |= POLLIN;
    return mask;
}

/* Live requests end without CQEs; the memory stays while mappings use it. */
static void ring_file_release(open_file_t *file) {
    io_uring_ring_t *ring = file->private_data;
    while (ring->requests) io_uring_request_finish(ring->requests);
    io_uring_resources_release(ring);
    while (ring->overflow_first) {
        io_uring_overflow_t *overflow = ring->overflow_first;
        ring->overflow_first = overflow->next;
        kfree(overflow);
    }
    vnode_file_release(file);
}

static const file_operations_t ring_file_operations = { .poll = ring_file_poll, .release = ring_file_release };

/* The ring behind fd with a file reference (io_uring_enter may sleep), or NULL with *error set. */
static open_file_t *ring_file_reference(int64_t fd, int64_t *error) {
    open_file_t *file = fd_get_reference(fd_table_current(), (int)fd);
    if (!file) { *error = -EBADF; return NULL; }
    if (io_uring_is_ring_file(file)) return file;
    open_file_release(file);
    *error = -EOPNOTSUPP;
    return NULL;
}

/* IORING_SETUP_SINGLE_ISSUER: only the creating thread submits and registers (Linux submitter_task). */
static int issuer_allowed(const io_uring_ring_t *ring) {
    return !(ring->setup_flags & IORING_SETUP_SINGLE_ISSUER) || sched_current()->tid == ring->submitter_tid;
}

static int ring_tree_less(const balanced_tree_node_t *first, const balanced_tree_node_t *second, size_t offset) {
    const io_uring_request_t *left  = (const io_uring_request_t *)((const char *)first - offset);
    const io_uring_request_t *right = (const io_uring_request_t *)((const char *)second - offset);
    uint64_t left_key  = offset == offsetof(io_uring_request_t, cancel_node) ? left->entry.user_data : left->completion_target;
    uint64_t right_key = offset == offsetof(io_uring_request_t, cancel_node) ? right->entry.user_data : right->completion_target;
    if (left_key != right_key) return left_key < right_key;
    return (uintptr_t)left < (uintptr_t)right;
}

static int cancelable_less(const balanced_tree_node_t *first, const balanced_tree_node_t *second) {
    return ring_tree_less(first, second, offsetof(io_uring_request_t, cancel_node));
}

static int timeout_less(const balanced_tree_node_t *first, const balanced_tree_node_t *second) {
    return ring_tree_less(first, second, offsetof(io_uring_request_t, timeout_node));
}

static int buffer_group_less(const balanced_tree_node_t *first, const balanced_tree_node_t *second) {
    const io_uring_buffer_group_t *left = (const io_uring_buffer_group_t *)first, *right = (const io_uring_buffer_group_t *)second;
    return left->identifier < right->identifier;
}

static io_uring_ring_t *ring_create(const uint32_t sizes[2], uint32_t flags) {
    io_uring_ring_t *ring = kmalloc(sizeof(io_uring_ring_t));
    if (!ring) return NULL;
    memory_set(ring, 0, sizeof(*ring));
    ring->submission_entry_count = sizes[0];
    ring->completion_entry_count = sizes[1];
    ring->setup_flags            = flags;
    if (ring_memory_allocate(ring) < 0) { ring_memory_free(ring); return NULL; }
    ring->shared->submission_ring_mask    = sizes[0] - 1;
    ring->shared->completion_ring_mask    = sizes[1] - 1;
    ring->shared->submission_ring_entries = sizes[0];
    ring->shared->completion_ring_entries = sizes[1];
    ring->submitter_tid          = sched_current()->tid;
    ring->cancelable.less        = cancelable_less;
    ring->counted_timeouts.less  = timeout_less;
    ring->buffer_groups.less     = buffer_group_less;
    ring->memory_node.ops        = &ring_memory_operations;
    ring->memory_node.private    = ring;
    ring->memory_node.size       = (ring->shared_pages + ring->entries_pages) * USER_PAGE_SIZE;
    return ring;
}

/* Linux io_uring_create: entries rounded up to a power of two, the CQ twice the SQ unless IORING_SETUP_CQSIZE. */
static int setup_validate(const struct io_uring_params *parameters, uint32_t entries, uint32_t sizes[2]) {
    uint32_t flags = parameters->flags;
    if (parameters->resv[0] || parameters->resv[1] || parameters->resv[2] || (flags & ~SUPPORTED_SETUP_FLAGS)) return -EINVAL;
    if ((flags & IORING_SETUP_TASKRUN_FLAG) && !(flags & (IORING_SETUP_COOP_TASKRUN | IORING_SETUP_DEFER_TASKRUN))) return -EINVAL;
    if ((flags & IORING_SETUP_DEFER_TASKRUN) && !(flags & IORING_SETUP_SINGLE_ISSUER)) return -EINVAL;
    if (!entries) return -EINVAL;
    if (entries > RING_ENTRIES_MAX) {
        if (!(flags & IORING_SETUP_CLAMP)) return -EINVAL;
        entries = RING_ENTRIES_MAX;
    }
    sizes[0] = round_up_power_of_two(entries);
    if (!(flags & IORING_SETUP_CQSIZE)) { sizes[1] = 2 * sizes[0]; return 0; }
    uint32_t completions = parameters->cq_entries;
    if (!completions) return -EINVAL;
    if (completions > COMPLETION_ENTRIES_MAX) {
        if (!(flags & IORING_SETUP_CLAMP)) return -EINVAL;
        completions = COMPLETION_ENTRIES_MAX;
    }
    sizes[1] = round_up_power_of_two(completions);
    return sizes[1] < sizes[0] ? -EINVAL : 0;
}

static void ring_parameters_fill(const io_uring_ring_t *ring, struct io_uring_params *parameters) {
    parameters->sq_entries = ring->submission_entry_count;
    parameters->cq_entries = ring->completion_entry_count;
    parameters->features   = RING_FEATURES;
    parameters->sq_off = (struct io_sqring_offsets){
        .head  = offsetof(io_uring_shared_t, submission_head),      .tail         = offsetof(io_uring_shared_t, submission_tail),
        .ring_mask = offsetof(io_uring_shared_t, submission_ring_mask), .ring_entries = offsetof(io_uring_shared_t, submission_ring_entries),
        .flags = offsetof(io_uring_shared_t, submission_flags),     .dropped      = offsetof(io_uring_shared_t, submission_dropped),
        .array = ring->submission_array ? (uint32_t)((uint8_t *)ring->submission_array - (uint8_t *)ring->shared) : 0,
    };
    parameters->cq_off = (struct io_cqring_offsets){
        .head  = offsetof(io_uring_shared_t, completion_head),      .tail         = offsetof(io_uring_shared_t, completion_tail),
        .ring_mask = offsetof(io_uring_shared_t, completion_ring_mask), .ring_entries = offsetof(io_uring_shared_t, completion_ring_entries),
        .overflow = offsetof(io_uring_shared_t, completion_overflow), .cqes        = offsetof(io_uring_shared_t, completions),
        .flags = offsetof(io_uring_shared_t, completion_flags),
    };
}

/* ── Syscalls ────────────────────────────────────────────────────────── */

static int64_t sys_io_uring_setup(uint64_t entries, uint64_t parameters_address) {
    struct io_uring_params parameters;
    if (copy_from_user(&parameters, parameters_address, sizeof(parameters)) < 0) return -EFAULT;
    uint32_t sizes[2];
    int error = setup_validate(&parameters, (uint32_t)entries, sizes);
    if (error) return error;
    io_uring_ring_t *ring = ring_create(sizes, parameters.flags);
    if (!ring) return -ENOMEM;
    open_file_t *file;
    error = open_file_from_vnode(&ring->memory_node, "anon_inode:[io_uring]", O_RDWR, &file);
    if (error) { ring_memory_free(ring); return error; }
    file->operations   = &ring_file_operations;
    file->private_data = ring;
    ring->file         = file;
    ring_parameters_fill(ring, &parameters);
    if (copy_to_user(parameters_address, &parameters, sizeof(parameters)) < 0) { open_file_release(file); return -EFAULT; }
    return fd_install(fd_table_current(), file, 0, 1);
}

/* Runs woken requests, submits, then waits with IORING_ENTER_GETEVENTS; returns the submitted count, else the wait result. */
static int64_t sys_io_uring_enter(int64_t fd, uint64_t to_submit, uint64_t min_complete, uint64_t flags,
                                  uint64_t argument, uint64_t argument_size) {
    if (flags & ~(uint64_t)SUPPORTED_ENTER_FLAGS) return -EINVAL;
    int64_t result = 0;
    open_file_t *file = ring_file_reference(fd, &result);
    if (!file) return result;
    io_uring_ring_t *ring = file->private_data;
    io_uring_task_run(linux_current_process());
    if ((uint32_t)to_submit) result = issuer_allowed(ring) ? io_uring_submit(ring, (uint32_t)to_submit) : -EEXIST;
    io_uring_task_run(linux_current_process());
    overflow_flush(ring);
    if ((flags & IORING_ENTER_GETEVENTS) && result == (int64_t)(uint32_t)to_submit) {
        wait_arguments_t wait;
        int64_t waited = wait_arguments_import(flags, argument, argument_size, &wait);
        if (!waited) waited = ring_wait(ring, (uint32_t)min_complete, &wait);
        if (!result) result = waited;
    }
    open_file_release(file);
    return result;
}

static int64_t sys_io_uring_register(int64_t fd, uint64_t opcode, uint64_t argument, uint64_t count) {
    int64_t result = 0;
    open_file_t *file = ring_file_reference(fd, &result);
    if (!file) return result;
    io_uring_ring_t *ring = file->private_data;
    result = issuer_allowed(ring) ? io_uring_register_operation(ring, (uint32_t)opcode, argument, (uint32_t)count) : -EEXIST;
    open_file_release(file);
    return result;
}

void linux_register_io_uring_syscalls(syscall_fn_t *table) {
    SYSCALL(table, 425, sys_io_uring_setup);
    SYSCALL(table, 426, sys_io_uring_enter);
    SYSCALL(table, 427, sys_io_uring_register);
}
