/* kernel/linux/io_uring.c — io_uring rings, submission and completion (Linux io_uring/); see docs/linux-abi.md ("io_uring"). */
#include "task.h"
#include "syscall.h"
#include "io_uring_uapi.h"
#include "../../kernel/mm/heap.h"
#include "../../kernel/mm/pmm.h"
#include "../../kernel/mm/vmm.h"
#include "../../kernel/mm/user_memory.h"
#include "../../kernel/sched/timer.h"
#include "../../kernel/sched/balanced_tree.h"
#include "platform/system_timer.h"
#include <stddef.h>

#define RING_ENTRIES_MAX        32768                    /* IORING_MAX_ENTRIES */
#define COMPLETION_ENTRIES_MAX  (2 * RING_ENTRIES_MAX)   /* IORING_MAX_CQ_ENTRIES */
#define CACHE_LINE_SIZE         64
#define OVERFLOW_ENTRIES_MAX    4096    /* beyond this a CQE is dropped and counted, as when Linux cannot allocate one */
#define OPERATION_COUNT         (IORING_OP_RECV + 1)     /* the probe lists opcodes 0 .. IORING_OP_RECV */
#define POLL_EVENTS_MASK        0xFFFF                   /* poll32_events: POLL* bits; EPOLL* flags sit above */
#define ALWAYS_REPORTED         (POLLERR | POLLHUP)
#define CURRENT_POSITION        UINT64_MAX               /* sqe->off of reads and writes: use the file position */
#define ACCEPT_FLAGS            (SOCK_CLOEXEC | SOCK_NONBLOCK)
#define SUPPORTED_ENTRY_FLAGS   (IOSQE_ASYNC | IOSQE_CQE_SKIP_SUCCESS)
#define SUPPORTED_RW_FLAGS      (RWF_HIPRI | RWF_NOWAIT)
#define SUPPORTED_ENTER_FLAGS   (IORING_ENTER_GETEVENTS | IORING_ENTER_SQ_WAKEUP | IORING_ENTER_SQ_WAIT | IORING_ENTER_EXT_ARG)
#define SUPPORTED_TIMEOUT_FLAGS (IORING_TIMEOUT_ABS | IORING_TIMEOUT_BOOTTIME | IORING_TIMEOUT_REALTIME | IORING_TIMEOUT_ETIME_SUCCESS)
#define SUPPORTED_SETUP_FLAGS   (IORING_SETUP_CQSIZE | IORING_SETUP_CLAMP | IORING_SETUP_SUBMIT_ALL | IORING_SETUP_COOP_TASKRUN | \
                                 IORING_SETUP_TASKRUN_FLAG | IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN |       \
                                 IORING_SETUP_NO_SQARRAY)
#define RING_FEATURES           (IORING_FEAT_SINGLE_MMAP | IORING_FEAT_NODROP | IORING_FEAT_RW_CUR_POS | IORING_FEAT_FAST_POLL | \
                                 IORING_FEAT_POLL_32BITS | IORING_FEAT_EXT_ARG | IORING_FEAT_CQE_SKIP)
#define PROBE_SIZE_MAX          (sizeof(struct io_uring_probe) + OPERATION_COUNT * sizeof(struct io_uring_probe_op))

/* x86_64 numbers of the syscalls the operations run */
enum {
    SYSCALL_READ = 0, SYSCALL_WRITE = 1, SYSCALL_PREAD64 = 17, SYSCALL_PWRITE64 = 18, SYSCALL_READV = 19,
    SYSCALL_WRITEV = 20, SYSCALL_CONNECT = 42, SYSCALL_SENDTO = 44, SYSCALL_RECVFROM = 45, SYSCALL_FSYNC = 74,
    SYSCALL_FDATASYNC = 75, SYSCALL_ACCEPT4 = 288, SYSCALL_PREADV = 295, SYSCALL_PWRITEV = 296,
};

/* Memory behind IORING_OFF_SQ_RING and IORING_OFF_CQ_RING (Linux struct io_rings); user space finds fields by offset. */
typedef struct io_uring_shared {
    uint32_t submission_head __attribute__((aligned(CACHE_LINE_SIZE)));
    uint32_t submission_tail;
    uint32_t completion_head __attribute__((aligned(CACHE_LINE_SIZE)));
    uint32_t completion_tail;
    uint32_t submission_ring_mask __attribute__((aligned(CACHE_LINE_SIZE)));
    uint32_t completion_ring_mask;
    uint32_t submission_ring_entries;
    uint32_t completion_ring_entries;
    uint32_t submission_dropped;
    uint32_t submission_flags;       /* IORING_SQ_* */
    uint32_t completion_flags;       /* written by user space only */
    uint32_t completion_overflow;
    struct io_uring_cqe completions[] __attribute__((aligned(CACHE_LINE_SIZE)));
} io_uring_shared_t;

struct io_uring_request;

/* One entry on a wait queue a request depends on; its wake-up puts the request on the ready list. */
typedef struct io_uring_hook {
    linux_wait_entry_t       wait;            /* first member */
    linux_wait_queue_t      *queue;
    struct io_uring_request *request;
    struct io_uring_hook    *next;
} io_uring_hook_t;

typedef struct io_uring_request {
    struct io_uring_sqe      entry;           /* copied once at submission */
    struct io_uring_ring    *ring;
    open_file_t             *file;            /* referenced; NULL for operations without a file */
    io_uring_hook_t         *hooks;
    uint32_t                 poll_events;     /* events the hooks wait for */
    uint8_t                  allocated;       /* on the heap and the in-flight list, else a submission's stack copy */
    uint8_t                  ready;
    uint8_t                  in_tree;         /* a poll request by user_data, or a timeout with a completion count */
    uint8_t                  timer_armed;
    uint8_t                  connect_in_progress;
    struct io_uring_request *ready_next;
    struct io_uring_request *ready_previous;
    struct io_uring_request *in_flight_next;
    struct io_uring_request *in_flight_previous;
    balanced_tree_node_t     tree_node;
    uint64_t                 completion_target;   /* counted timeout: done once this many completions were posted */
    timer_event_t            timer;
    linux_wait_queue_t       timer_queue;         /* woken by the services thread when the timer expires */
} io_uring_request_t;

/* A completion that did not fit into the full ring (IORING_FEAT_NODROP). */
typedef struct io_uring_overflow {
    struct io_uring_cqe       completion;
    struct io_uring_overflow *next;
} io_uring_overflow_t;

typedef struct io_uring_ring {
    vnode_t              memory_node;          /* what mmap maps; its last release frees the ring */
    io_uring_shared_t   *shared;
    struct io_uring_sqe *submission_entries;
    uint32_t            *submission_array;     /* NULL with IORING_SETUP_NO_SQARRAY */
    uint64_t             shared_physical, entries_physical;
    uint64_t             shared_pages, entries_pages;
    uint32_t             submission_entry_count, completion_entry_count;
    uint32_t             setup_flags;          /* IORING_SETUP_* */
    uint32_t             submission_head;      /* kernel copies of the indexes the kernel owns */
    uint32_t             completion_tail;
    uint64_t             counted_completions;  /* completions posted by operations other than timeouts */
    uint64_t             owner_pid;            /* requests run in the creating process (user memory, descriptors) */
    address_space_t     *owner_address_space;
    linux_wait_queue_t   waiters;              /* io_uring_enter sleepers and pollers of the ring file */
    io_uring_request_t  *ready_first, *ready_last;
    io_uring_request_t  *in_flight;
    balanced_tree_t      poll_requests;        /* by user_data, for IORING_OP_POLL_REMOVE */
    balanced_tree_t      counted_timeouts;     /* by completion_target */
    io_uring_overflow_t *overflow_first, *overflow_last;
    uint32_t             overflow_count;
} io_uring_ring_t;

static const file_operations_t ring_file_operations;
static void request_complete(io_uring_request_t *request, int64_t result);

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
static vnode_t *ring_mmap_redirect(open_file_t *file, uint64_t *offset, int *error) {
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

/* ── Lists and trees ─────────────────────────────────────────────────── */

static int poll_request_less(const balanced_tree_node_t *first, const balanced_tree_node_t *second) {
    const io_uring_request_t *left  = BALANCED_TREE_ENTRY(first, io_uring_request_t, tree_node);
    const io_uring_request_t *right = BALANCED_TREE_ENTRY(second, io_uring_request_t, tree_node);
    if (left->entry.user_data != right->entry.user_data) return left->entry.user_data < right->entry.user_data;
    return (uintptr_t)left < (uintptr_t)right;
}

static int timeout_less(const balanced_tree_node_t *first, const balanced_tree_node_t *second) {
    const io_uring_request_t *left  = BALANCED_TREE_ENTRY(first, io_uring_request_t, tree_node);
    const io_uring_request_t *right = BALANCED_TREE_ENTRY(second, io_uring_request_t, tree_node);
    if (left->completion_target != right->completion_target) return left->completion_target < right->completion_target;
    return (uintptr_t)left < (uintptr_t)right;
}

/* A poll request submitted with user_data, O(log n): nodes with an equal key lie on the search path. */
static io_uring_request_t *poll_request_find(const io_uring_ring_t *ring, uint64_t user_data) {
    balanced_tree_node_t *node = ring->poll_requests.root;
    while (node) {
        io_uring_request_t *request = BALANCED_TREE_ENTRY(node, io_uring_request_t, tree_node);
        if (request->entry.user_data == user_data) return request;
        node = user_data < request->entry.user_data ? node->left : node->right;
    }
    return NULL;
}

static balanced_tree_t *request_tree(io_uring_request_t *request) {
    return request->entry.opcode == IORING_OP_TIMEOUT ? &request->ring->counted_timeouts : &request->ring->poll_requests;
}

/* Puts the request on the ready list and wakes io_uring_enter; IORING_SQ_TASKRUN tells liburing to enter the kernel. */
static void ready_append(io_uring_request_t *request) {
    if (request->ready) return;
    io_uring_ring_t *ring = request->ring;
    request->ready          = 1;
    request->ready_next     = NULL;
    request->ready_previous = ring->ready_last;
    if (ring->ready_last) ring->ready_last->ready_next = request;
    else ring->ready_first = request;
    ring->ready_last = request;
    __atomic_fetch_or(&ring->shared->submission_flags, IORING_SQ_TASKRUN, __ATOMIC_RELEASE);
    linux_wait_queue_wake(&ring->waiters, POLLIN);
}

static void ready_remove(io_uring_request_t *request) {
    io_uring_ring_t *ring = request->ring;
    if (request->ready_previous) request->ready_previous->ready_next = request->ready_next;
    else ring->ready_first = request->ready_next;
    if (request->ready_next) request->ready_next->ready_previous = request->ready_previous;
    else ring->ready_last = request->ready_previous;
    request->ready = 0;
}

/* Moves a submission's stack copy to the heap and the in-flight list, before anything points at it. */
static io_uring_request_t *request_detach(const io_uring_request_t *submitted) {
    io_uring_request_t *request = kmalloc(sizeof(io_uring_request_t));
    if (!request) return NULL;
    *request = *submitted;
    request->allocated = 1;
    io_uring_ring_t *ring = request->ring;
    request->in_flight_previous = NULL;
    request->in_flight_next     = ring->in_flight;
    if (ring->in_flight) ring->in_flight->in_flight_previous = request;
    ring->in_flight = request;
    return request;
}

static void in_flight_remove(io_uring_request_t *request) {
    io_uring_ring_t *ring = request->ring;
    if (request->in_flight_previous) request->in_flight_previous->in_flight_next = request->in_flight_next;
    else ring->in_flight = request->in_flight_next;
    if (request->in_flight_next) request->in_flight_next->in_flight_previous = request->in_flight_previous;
}

/* ── Wait queue hooks ────────────────────────────────────────────────── */

/* Wake-up callback (Linux io_poll_wake): O(1); the operation runs later in io_uring_enter of the owner. */
static int request_hook_wake(linux_wait_entry_t *wait, int events) {
    io_uring_request_t *request = ((io_uring_hook_t *)wait)->request;
    if (!((uint32_t)events & (request->poll_events | ALWAYS_REPORTED))) return 0;
    ready_append(request);
    return 1;
}

static int request_hook_add(io_uring_request_t *request, linux_wait_queue_t *queue) {
    io_uring_hook_t *hook = kmalloc(sizeof(io_uring_hook_t));
    if (!hook) return -ENOMEM;
    *hook = (io_uring_hook_t){ .wait = { .wake = request_hook_wake }, .queue = queue, .request = request, .next = request->hooks };
    request->hooks = hook;
    linux_wait_queue_add(queue, &hook->wait);
    return 0;
}

typedef struct request_registration {
    poll_table_t        table;                /* first member */
    io_uring_request_t *request;
    int                 error;
} request_registration_t;

static void request_register_queue(poll_table_t *table, linux_wait_queue_t *queue) {
    request_registration_t *registration = (request_registration_t *)table;
    int error = request_hook_add(registration->request, queue);
    if (error) registration->error = error;
}

static void request_disarm(io_uring_request_t *request) {
    while (request->hooks) {
        io_uring_hook_t *hook = request->hooks;
        request->hooks = hook->next;
        linux_wait_queue_remove(hook->queue, &hook->wait);
        kfree(hook);
    }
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

/* A full ring keeps completions on the overflow list until user space makes room (IORING_FEAT_NODROP). */
static void completion_post(io_uring_ring_t *ring, uint64_t user_data, int32_t result) {
    struct io_uring_cqe completion = { .user_data = user_data, .res = result, .flags = 0 };
    if (ring->overflow_first || !completion_write(ring, &completion)) {
        io_uring_overflow_t *overflow = ring->overflow_count < OVERFLOW_ENTRIES_MAX ? kmalloc(sizeof(io_uring_overflow_t)) : NULL;
        if (!overflow) { __atomic_fetch_add(&ring->shared->completion_overflow, 1, __ATOMIC_RELAXED); return; }
        *overflow = (io_uring_overflow_t){ .completion = completion };
        ring->overflow_count++;
        if (ring->overflow_last) ring->overflow_last->next = overflow;
        else ring->overflow_first = overflow;
        ring->overflow_last = overflow;
        __atomic_fetch_or(&ring->shared->submission_flags, IORING_SQ_CQ_OVERFLOW, __ATOMIC_RELEASE);
    }
    linux_wait_queue_wake(&ring->waiters, POLLIN);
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

/* Releases everything the request holds, without a completion; the file goes last (its release may wake queues). */
static void request_finish(io_uring_request_t *request) {
    if (request->timer_armed) {
        timer_event_cancel(&request->timer);
        linux_wait_queue_destroy(&request->timer_queue);
    }
    request_disarm(request);
    if (request->ready) ready_remove(request);
    if (request->in_tree) balanced_tree_remove(request_tree(request), &request->tree_node);
    if (request->allocated) in_flight_remove(request);
    if (request->file) open_file_release(request->file);
    if (request->allocated) kfree(request);
}

/* Counted timeouts whose completion count was reached complete with 0, smallest target first. */
static void timeouts_check(io_uring_ring_t *ring) {
    for (balanced_tree_node_t *node; (node = balanced_tree_first(&ring->counted_timeouts)); ) {
        io_uring_request_t *request = BALANCED_TREE_ENTRY(node, io_uring_request_t, tree_node);
        if (request->completion_target > ring->counted_completions) return;
        request_complete(request, 0);
    }
}

/* Posts the CQE (unless IOSQE_CQE_SKIP_SUCCESS hides a success); completions of timeouts are not counted. */
static void request_complete(io_uring_request_t *request, int64_t result) {
    io_uring_ring_t *ring = request->ring;
    if (result == -ERESTARTSYS) result = -EINTR;   /* a CQE cannot restart its operation */
    int counted = request->entry.opcode != IORING_OP_TIMEOUT;
    int posted  = !(result >= 0 && (request->entry.flags & IOSQE_CQE_SKIP_SUCCESS));
    if (posted) completion_post(ring, request->entry.user_data, (int32_t)result);
    request_finish(request);
    if (!posted || !counted) return;
    ring->counted_completions++;
    timeouts_check(ring);
}

/* ── Operations ──────────────────────────────────────────────────────── */

static int operation_supported(uint8_t opcode) {
    switch (opcode) {
    case IORING_OP_NOP:  case IORING_OP_READV: case IORING_OP_WRITEV: case IORING_OP_FSYNC: case IORING_OP_POLL_ADD:
    case IORING_OP_POLL_REMOVE: case IORING_OP_TIMEOUT: case IORING_OP_ACCEPT: case IORING_OP_CONNECT:
    case IORING_OP_CLOSE: case IORING_OP_READ: case IORING_OP_WRITE: case IORING_OP_SEND: case IORING_OP_RECV:
        return 1;
    default:
        return 0;
    }
}

static int timeout_validate(const struct io_uring_sqe *entry) {
    uint32_t flags = entry->timeout_flags;
    if (entry->buf_index || entry->len != 1 || entry->file_index || (flags & ~SUPPORTED_TIMEOUT_FLAGS)) return -EINVAL;
    return (flags & IORING_TIMEOUT_BOOTTIME) && (flags & IORING_TIMEOUT_REALTIME) ? -EINVAL : 0;
}

/* The field checks of the Linux *_prep functions; multishot, fixed files and buffer selection are not supported. */
static int operation_validate(const struct io_uring_sqe *entry) {
    switch (entry->opcode) {
    case IORING_OP_READ: case IORING_OP_WRITE: case IORING_OP_READV: case IORING_OP_WRITEV:
        return (entry->rw_flags & ~SUPPORTED_RW_FLAGS) ? -EOPNOTSUPP : 0;
    case IORING_OP_FSYNC:
        return entry->addr || entry->buf_index || entry->file_index || (entry->fsync_flags & ~IORING_FSYNC_DATASYNC) ? -EINVAL : 0;
    case IORING_OP_POLL_ADD:
        return entry->buf_index || entry->off || entry->addr || entry->len ? -EINVAL : 0;
    case IORING_OP_POLL_REMOVE:
        return entry->buf_index || entry->file_index || entry->len ? -EINVAL : 0;
    case IORING_OP_TIMEOUT:
        return timeout_validate(entry);
    case IORING_OP_ACCEPT:
        return entry->len || entry->buf_index || entry->ioprio || entry->file_index || (entry->accept_flags & ~ACCEPT_FLAGS) ? -EINVAL : 0;
    case IORING_OP_CONNECT:
        return entry->len || entry->buf_index || entry->rw_flags || entry->file_index ? -EINVAL : 0;
    case IORING_OP_SEND: case IORING_OP_RECV:
        return entry->buf_index || (entry->ioprio & ~IORING_RECVSEND_POLL_FIRST) ? -EINVAL : 0;
    case IORING_OP_CLOSE:
        return entry->off || entry->addr || entry->len || entry->rw_flags || entry->buf_index || entry->file_index ? -EINVAL : 0;
    default:
        return 0;
    }
}

static int operation_needs_file(uint8_t opcode) {
    return opcode != IORING_OP_NOP && opcode != IORING_OP_POLL_REMOVE && opcode != IORING_OP_TIMEOUT && opcode != IORING_OP_CLOSE;
}

/* Linux io_init_req and the *_prep checks: a failure ends the submission batch unless IORING_SETUP_SUBMIT_ALL. */
static int request_validate(const struct io_uring_sqe *entry) {
    if (!operation_supported(entry->opcode) || (entry->flags & ~SUPPORTED_ENTRY_FLAGS) || entry->personality) return -EINVAL;
    return operation_validate(entry);
}

/* An I/O request keeps a reference on the file it was submitted on; a ring cannot wait on its own file (a cycle). */
static int request_file_assign(io_uring_request_t *request) {
    if (!operation_needs_file(request->entry.opcode)) return 0;
    request->file = fd_get_reference(fd_table_current(), request->entry.fd);
    if (!request->file) return -EBADF;
    return request->file->private_data == request->ring && request->file->operations == &ring_file_operations ? -EBADF : 0;
}

/* The syscall an operation runs and its arguments: Linux io_read, io_send, ... call the same file and socket code. */
static uint64_t operation_syscall(const io_uring_request_t *request, uint64_t arguments[6]) {
    const struct io_uring_sqe *entry = &request->entry;
    int positional = entry->off != CURRENT_POSITION && open_file_seekable(request->file);   /* streams ignore the offset */
    arguments[0] = (uint64_t)(int64_t)entry->fd;
    arguments[1] = entry->addr;
    arguments[2] = entry->len;
    arguments[3] = entry->off;
    switch (entry->opcode) {
    case IORING_OP_READ:   return positional ? SYSCALL_PREAD64 : SYSCALL_READ;
    case IORING_OP_WRITE:  return positional ? SYSCALL_PWRITE64 : SYSCALL_WRITE;
    case IORING_OP_READV:  return positional ? SYSCALL_PREADV : SYSCALL_READV;
    case IORING_OP_WRITEV: return positional ? SYSCALL_PWRITEV : SYSCALL_WRITEV;
    case IORING_OP_FSYNC:  return (entry->fsync_flags & IORING_FSYNC_DATASYNC) ? SYSCALL_FDATASYNC : SYSCALL_FSYNC;
    case IORING_OP_RECV:   arguments[3] = entry->msg_flags; return SYSCALL_RECVFROM;
    case IORING_OP_SEND:   arguments[3] = entry->msg_flags | MSG_NOSIGNAL; return SYSCALL_SENDTO;   /* Linux io_sendmsg_prep */
    case IORING_OP_ACCEPT: arguments[2] = entry->addr2; arguments[3] = entry->accept_flags; return SYSCALL_ACCEPT4;
    default:               arguments[2] = entry->addr2; return SYSCALL_CONNECT;
    }
}

/* nonblocking: the operation returns -EAGAIN where it would sleep (file_nonblocking reports the call). */
static int64_t request_execute(const io_uring_request_t *request, int nonblocking) {
    uint64_t arguments[6] = { 0 };
    uint64_t number = operation_syscall(request, arguments);
    linux_thread_t *self = linux_current_thread();
    self->call_nonblocking = nonblocking;
    int64_t result = linux_syscall_invoke(number, arguments);
    self->call_nonblocking = 0;
    return result;
}

static uint32_t operation_poll_events(uint8_t opcode) {
    switch (opcode) {
    case IORING_OP_WRITE: case IORING_OP_WRITEV: case IORING_OP_SEND: case IORING_OP_CONNECT: return POLLOUT;
    default:                                                                                  return POLLIN;
    }
}

/* RWF_NOWAIT and MSG_DONTWAIT ask for -EAGAIN instead of a wait (Linux REQ_F_NOWAIT). */
static int request_no_wait(const io_uring_request_t *request) {
    switch (request->entry.opcode) {
    case IORING_OP_READ: case IORING_OP_WRITE: case IORING_OP_READV: case IORING_OP_WRITEV:
        return (request->entry.rw_flags & RWF_NOWAIT) != 0;
    case IORING_OP_SEND: case IORING_OP_RECV:
        return (request->entry.msg_flags & MSG_DONTWAIT) != 0;
    default:
        return 0;
    }
}

/* -EAGAIN, or a connect still in progress: wait for readiness and run the operation again. */
static int request_would_block(io_uring_request_t *request, int64_t result) {
    if (request->entry.opcode == IORING_OP_CONNECT && result == -EINPROGRESS) request->connect_in_progress = 1;
    return result == -EAGAIN || (request->connect_in_progress && (result == -EINPROGRESS || result == -EALREADY));
}

/* A connect that was in progress succeeded once connect reports -EISCONN (Linux io_connect reads sock_error). */
static int64_t request_result(const io_uring_request_t *request, int64_t result) {
    return request->connect_in_progress && result == -EISCONN ? 0 : result;
}

/* A file that registered no wait queue cannot wake the request: poll reports its mask, I/O blocks (Linux io-wq). */
static int64_t request_run_unhooked(const io_uring_request_t *request, int mask) {
    if (request->entry.opcode == IORING_OP_POLL_ADD) return mask & (int)(request->poll_events | ALWAYS_REPORTED);
    return request_execute(request, 0);
}

/* Hooks the request onto every queue its file's poll registers (Linux vfs_poll with io_poll_queue_proc). */
static void request_arm(io_uring_request_t *request) {
    request_registration_t registration = { .table = { .register_queue = request_register_queue }, .request = request };
    open_file_t *file = request->file;
    int mask = file->operations->poll ? file->operations->poll(file, &registration.table) : POLLIN | POLLOUT;
    if (registration.error) { request_complete(request, registration.error); return; }
    if (!request->hooks) { request_complete(request, request_run_unhooked(request, mask)); return; }
    if (mask & (int)(request->poll_events | ALWAYS_REPORTED)) ready_append(request);
}

/* Linux fast poll: try without sleeping, else wait on the file's queues instead of blocking the caller. */
static void request_issue(io_uring_request_t *submitted) {
    uint8_t opcode = submitted->entry.opcode;
    submitted->poll_events = operation_poll_events(opcode);
    int poll_first = (opcode == IORING_OP_SEND || opcode == IORING_OP_RECV) && (submitted->entry.ioprio & IORING_RECVSEND_POLL_FIRST);
    int ready = opcode == IORING_OP_CONNECT ||
                (!poll_first && (file_poll(submitted->file) & (int)(submitted->poll_events | ALWAYS_REPORTED)));
    if (ready) {
        int64_t result = request_execute(submitted, 1);
        if (!request_would_block(submitted, result)) { request_complete(submitted, request_result(submitted, result)); return; }
    }
    if (request_no_wait(submitted)) { request_complete(submitted, -EAGAIN); return; }
    io_uring_request_t *request = request_detach(submitted);
    if (!request) { request_complete(submitted, -ENOMEM); return; }
    request_arm(request);
}

/* A woken request: a timeout expired, a poll may be ready, an I/O operation runs again on the file it was submitted on. */
static void request_retry(io_uring_request_t *request) {
    if (request->entry.opcode == IORING_OP_TIMEOUT) { request_complete(request, -ETIME); return; }
    if (request->entry.opcode == IORING_OP_POLL_ADD) {
        int mask = file_poll(request->file) & (int)(request->poll_events | ALWAYS_REPORTED);
        if (mask) request_complete(request, mask);
        return;
    }
    if (fd_get(fd_table_current(), request->entry.fd) != request->file) { request_complete(request, -EBADF); return; }
    int64_t result = request_execute(request, 1);
    if (!request_would_block(request, result)) request_complete(request, request_result(request, result));
}

/* ── Operations without file I/O ─────────────────────────────────────── */

/* Linux io_close: an io_uring descriptor cannot be closed through a ring. */
static int64_t close_execute(const io_uring_request_t *request) {
    fd_table_t *files = fd_table_current();
    open_file_t *file = fd_get(files, request->entry.fd);
    if (!file || file->operations == &ring_file_operations) return -EBADF;
    return fd_close(files, request->entry.fd);
}

static int64_t poll_remove_execute(io_uring_ring_t *ring, uint64_t user_data) {
    io_uring_request_t *target = poll_request_find(ring, user_data);
    if (!target) return -ENOENT;
    request_complete(target, -ECANCELED);
    return 0;
}

static void poll_start(io_uring_request_t *submitted) {
    submitted->poll_events = submitted->entry.poll32_events & POLL_EVENTS_MASK;
    int mask = file_poll(submitted->file) & (int)(submitted->poll_events | ALWAYS_REPORTED);
    if (mask) { request_complete(submitted, mask); return; }
    io_uring_request_t *request = request_detach(submitted);
    if (!request) { request_complete(submitted, -ENOMEM); return; }
    request->in_tree = 1;
    balanced_tree_insert(&request->ring->poll_requests, &request->tree_node);
    request_arm(request);
}

/* Interrupt context: the services thread wakes the request's queue, whose hook puts it on the ready list. */
static void timeout_expire(timer_event_t *timer) {
    io_uring_request_t *request = (io_uring_request_t *)((char *)timer - offsetof(io_uring_request_t, timer));
    linux_wait_queue_wake_deferred(&request->timer_queue, POLLIN);
}

static int timeout_clock(uint32_t flags) {
    if (flags & IORING_TIMEOUT_BOOTTIME) return CLOCK_BOOTTIME;
    return (flags & IORING_TIMEOUT_REALTIME) ? CLOCK_REALTIME : CLOCK_MONOTONIC;
}

/* Completes with -ETIME at the deadline, or with 0 once sqe->off other completions were posted (Linux io_timeout). */
static void timeout_start(io_uring_request_t *submitted) {
    struct timespec duration;
    uint32_t flags = submitted->entry.timeout_flags;
    if (copy_from_user(&duration, submitted->entry.addr, sizeof(duration)) < 0) { request_complete(submitted, -EFAULT); return; }
    if (duration.tv_sec < 0 || duration.tv_nsec < 0) { request_complete(submitted, -EINVAL); return; }
    uint64_t deadline_tick = linux_deadline_from_timespec(&duration, timeout_clock(flags), (flags & IORING_TIMEOUT_ABS) != 0);
    io_uring_request_t *request = request_detach(submitted);
    if (!request) { request_complete(submitted, -ENOMEM); return; }
    request->poll_events = POLLIN;
    if (request_hook_add(request, &request->timer_queue) < 0) { request_complete(request, -ENOMEM); return; }
    timer_event_initialize(&request->timer, timeout_expire);
    request->timer_armed = 1;
    timer_event_arm(&request->timer, deadline_tick * SYSTEM_TIMER_NANOSECONDS_PER_TICK);
    if (!request->entry.off) return;
    request->completion_target = request->ring->counted_completions + request->entry.off;
    request->in_tree = 1;
    balanced_tree_insert(&request->ring->counted_timeouts, &request->tree_node);
}

/* ── Submission and waiting ──────────────────────────────────────────── */

/* 0, or the validation error that was also posted as the request's CQE. */
static int request_submit(io_uring_ring_t *ring, const struct io_uring_sqe *entry) {
    io_uring_request_t request = { .entry = *entry, .ring = ring };
    int error = request_validate(&request.entry);
    if (error) { request_complete(&request, error); return error; }
    error = request_file_assign(&request);
    if (error) { request_complete(&request, error); return 0; }
    switch (request.entry.opcode) {
    case IORING_OP_NOP:         request_complete(&request, 0); break;
    case IORING_OP_FSYNC:       request_complete(&request, request_execute(&request, 0)); break;
    case IORING_OP_CLOSE:       request_complete(&request, close_execute(&request)); break;
    case IORING_OP_POLL_REMOVE: request_complete(&request, poll_remove_execute(ring, request.entry.addr)); break;
    case IORING_OP_TIMEOUT:     timeout_start(&request); break;
    case IORING_OP_POLL_ADD:    poll_start(&request); break;
    default:                    request_issue(&request); break;
    }
    return 0;
}

/* Linux io_submit_sqes: a bad index is dropped and ends the batch. */
static int64_t ring_submit(io_uring_ring_t *ring, uint32_t count) {
    uint32_t available = __atomic_load_n(&ring->shared->submission_tail, __ATOMIC_ACQUIRE) - ring->submission_head;
    if (available > ring->submission_entry_count) available = ring->submission_entry_count;
    if (count > available) count = available;
    uint32_t submitted = 0, mask = ring->submission_entry_count - 1;
    while (submitted < count) {
        uint32_t slot  = ring->submission_head++ & mask;
        uint32_t index = ring->submission_array ? __atomic_load_n(&ring->submission_array[slot], __ATOMIC_RELAXED) : slot;
        if (index >= ring->submission_entry_count) { ring->shared->submission_dropped++; break; }
        submitted++;
        if (request_submit(ring, &ring->submission_entries[index]) && !(ring->setup_flags & IORING_SETUP_SUBMIT_ALL)) break;
    }
    __atomic_store_n(&ring->shared->submission_head, ring->submission_head, __ATOMIC_RELEASE);
    return submitted;
}

/* Runs the woken requests (Linux task work, run here as with IORING_SETUP_DEFER_TASKRUN); returns how many ran. */
static uint32_t ring_run_ready(io_uring_ring_t *ring) {
    uint32_t ran = 0;
    for (io_uring_request_t *request; (request = ring->ready_first); ran++) {
        ready_remove(request);
        request_retry(request);
    }
    __atomic_fetch_and(&ring->shared->submission_flags, ~IORING_SQ_TASKRUN, __ATOMIC_RELEASE);
    overflow_flush(ring);
    return ran;
}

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

/* Sleeps on the ring's queue until minimum CQEs are ready (Linux io_cqring_wait): -ETIME or -EINTR only if none is. */
static int64_t ring_wait(io_uring_ring_t *ring, uint32_t minimum, const wait_arguments_t *wait) {
    int64_t result = signal_mask_apply_temporary(wait->mask_address, wait->mask_size);
    if (result) return result;
    if (minimum > ring->completion_entry_count) minimum = ring->completion_entry_count;
    for (;;) {
        uint32_t ran = ring_run_ready(ring);
        if (completion_ready_count(ring) >= minimum) break;
        if (ran) continue;
        if (wait->deadline_tick && tick_count >= wait->deadline_tick) { result = -ETIME; break; }
        if (linux_wait_queue_sleep(&ring->waiters, wait->deadline_tick) == WAIT_INTERRUPTED) { result = -EINTR; break; }
    }
    if (result && completion_ready_count(ring)) result = 0;
    signal_mask_finish_temporary(result);
    return result;
}

/* ── The ring file ───────────────────────────────────────────────────── */

/* Readable when CQEs, overflowed CQEs or woken requests wait (the latter need io_uring_enter); writable while the SQ has room. */
static int ring_file_poll(open_file_t *file, poll_table_t *table) {
    io_uring_ring_t *ring = file->private_data;
    poll_wait(table, &ring->waiters);
    uint32_t queued = __atomic_load_n(&ring->shared->submission_tail, __ATOMIC_ACQUIRE) - ring->submission_head;
    int mask = queued < ring->submission_entry_count ? POLLOUT : 0;
    if (completion_ready_count(ring) || ring->ready_first || ring->overflow_first) mask |= POLLIN;
    return mask;
}

/* In-flight requests end without completions; the memory stays while mappings use it. */
static void ring_file_release(open_file_t *file) {
    io_uring_ring_t *ring = file->private_data;
    while (ring->in_flight) request_finish(ring->in_flight);
    while (ring->overflow_first) {
        io_uring_overflow_t *overflow = ring->overflow_first;
        ring->overflow_first = overflow->next;
        kfree(overflow);
    }
    vnode_file_release(file);
}

static const file_operations_t ring_file_operations = { .poll = ring_file_poll, .release = ring_file_release };

static int ring_owned_by_caller(const io_uring_ring_t *ring) {
    linux_process_t *process = linux_current_process();
    return process->process->pid == ring->owner_pid && process->address_space == ring->owner_address_space;
}

/* The ring behind fd with a file reference (io_uring_enter may sleep), or NULL with *error set. */
static open_file_t *ring_file_reference(int64_t fd, int64_t *error) {
    open_file_t *file = fd_get_reference(fd_table_current(), (int)fd);
    if (!file) { *error = -EBADF; return NULL; }
    if (file->operations == &ring_file_operations) return file;
    open_file_release(file);
    *error = -EOPNOTSUPP;
    return NULL;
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
    ring->owner_pid             = linux_current_process()->process->pid;
    ring->owner_address_space   = linux_current_process()->address_space;
    ring->poll_requests.less    = poll_request_less;
    ring->counted_timeouts.less = timeout_less;
    ring->memory_node.ops       = &ring_memory_operations;
    ring->memory_node.private   = ring;
    ring->memory_node.size      = (ring->shared_pages + ring->entries_pages) * USER_PAGE_SIZE;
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

/* Linux io_probe: the buffer must be zeroed; every opcode up to IORING_OP_RECV is listed with its support bit. */
static int64_t ring_probe(uint64_t argument, uint64_t count) {
    if (count > OPERATION_COUNT) count = OPERATION_COUNT;
    uint64_t size = sizeof(struct io_uring_probe) + count * sizeof(struct io_uring_probe_op);
    uint64_t buffer[PROBE_SIZE_MAX / sizeof(uint64_t)];
    struct io_uring_probe *probe = (struct io_uring_probe *)buffer;
    if (copy_from_user(probe, argument, size) < 0) return -EFAULT;
    for (uint64_t index = 0; index < size; index++) if (((const uint8_t *)probe)[index]) return -EINVAL;
    probe->last_op = OPERATION_COUNT - 1;
    probe->ops_len = (uint8_t)count;
    for (uint8_t opcode = 0; opcode < count; opcode++) {
        probe->ops[opcode].op    = opcode;
        probe->ops[opcode].flags = operation_supported(opcode) ? IO_URING_OP_SUPPORTED : 0;
    }
    return copy_to_user(argument, probe, size) < 0 ? -EFAULT : 0;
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
    if (!ring_owned_by_caller(ring)) { open_file_release(file); return -EEXIST; }
    ring_run_ready(ring);
    if ((uint32_t)to_submit) result = ring_submit(ring, (uint32_t)to_submit);
    ring_run_ready(ring);
    if ((flags & IORING_ENTER_GETEVENTS) && result == (int64_t)(uint32_t)to_submit) {
        wait_arguments_t wait;
        int64_t waited = wait_arguments_import(flags, argument, argument_size, &wait);
        if (!waited) waited = ring_wait(ring, (uint32_t)min_complete, &wait);
        if (!result) result = waited;
    }
    open_file_release(file);
    return result;
}

/* Only IORING_REGISTER_PROBE: no registered files, buffers or eventfds yet. */
static int64_t sys_io_uring_register(int64_t fd, uint64_t opcode, uint64_t argument, uint64_t count) {
    int64_t result = 0;
    open_file_t *file = ring_file_reference(fd, &result);
    if (!file) return result;
    result = (uint32_t)opcode == IORING_REGISTER_PROBE ? ring_probe(argument, (uint32_t)count) : -EINVAL;
    open_file_release(file);
    return result;
}

void linux_register_io_uring_syscalls(syscall_fn_t *table) {
    SYSCALL(table, 425, sys_io_uring_setup);
    SYSCALL(table, 426, sys_io_uring_enter);
    SYSCALL(table, 427, sys_io_uring_register);
}
