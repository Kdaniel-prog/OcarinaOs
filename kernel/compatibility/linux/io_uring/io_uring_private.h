#pragma once
/* Shared by kernel/compatibility/linux/io_uring*.c (Linux io_uring/); see docs/kernel/linux-abi.md ("io_uring"). */
#include "compatibility/linux/process/task.h"
#include "io_uring.h"
#include "io_uring_uapi.h"
#include "sched/timer.h"
#include "lib/data_structures/balanced_tree.h"
#include "sched/sched.h"

#define REQUEST_ARMED         INT64_MIN            /* an operation's issue or retry: waiting, no completion yet */
#define ALWAYS_REPORTED       (POLLERR | POLLHUP)
#define CACHE_LINE_SIZE       64
#define OPERATION_COUNT       (IORING_OP_REMOVE_BUFFERS + 1)
#define OPCODE_ANY            0x100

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
    uint32_t completion_flags;       /* IORING_CQ_*, written by user space */
    uint32_t completion_overflow;
    struct io_uring_cqe completions[] __attribute__((aligned(CACHE_LINE_SIZE)));
} io_uring_shared_t;

struct io_uring_request;
struct io_uring_ring;

/* One entry on a wait queue a request depends on; its wake-up puts the request on its process's ready list. */
typedef struct io_uring_hook {
    linux_wait_entry_t       wait;            /* first member */
    linux_wait_queue_t      *queue;
    struct io_uring_request *request;
    struct io_uring_hook    *next;
} io_uring_hook_t;

/* Per Linux process (Linux io_uring_task): requests run only in the process that submitted them. */
typedef struct io_uring_task {
    struct io_uring_request *ready_first, *ready_last;   /* woken or startable requests, in order */
    struct io_uring_request *requests_first, *requests_last;  /* every live request it submitted, in order */
    int                      exiting;
} io_uring_task_t;

typedef struct io_uring_provided_buffer {
    uint64_t                         address;
    uint32_t                         length;
    uint16_t                         identifier;
    struct io_uring_provided_buffer *next;
} io_uring_provided_buffer_t;

/* IORING_OP_PROVIDE_BUFFERS group: buffers handed out first in, first out (Linux io_buffer_list). */
typedef struct io_uring_buffer_group {
    balanced_tree_node_t        node;
    uint16_t                    identifier;
    io_uring_provided_buffer_t *first, *last;
} io_uring_buffer_group_t;

typedef struct io_uring_request {
    struct io_uring_sqe      entry;           /* copied once at submission */
    struct io_uring_ring    *ring;
    io_uring_task_t         *task;
    open_file_t             *file;            /* referenced, assigned at issue (IORING_FEAT_LINKED_FILE) */
    io_uring_hook_t         *hooks;
    uint32_t                 poll_events;     /* events the hooks wait for */
    uint32_t                 completion_flags;   /* IORING_CQE_F_BUFFER and the buffer id */
    int32_t                  failure;         /* set before issue: the chain fails with it (Linux REQ_F_FAIL) */
    uint8_t                  issued, ready, cancelable, timer_armed, in_timeout_tree, deferred;
    uint8_t                  drain, connect_in_progress, multishot;
    uint8_t                  worker;          /* completes the way a Linux io-wq worker does: IOSQE_ASYNC, or a blocking call */
    uint64_t                 sequence;        /* requests submitted before this one, for IOSQE_IO_DRAIN */
    int64_t                  expected;        /* read/write length: less is a short transfer that breaks links */
    struct timespec          timeout_value;   /* timeouts: copied at prepare, armed at issue */
    io_uring_provided_buffer_t *selected_buffer;
    struct io_uring_request *link_next;       /* the chain member that starts after this one */
    struct io_uring_request *link_timeout;    /* the IORING_OP_LINK_TIMEOUT guarding this request */
    struct io_uring_request *link_target;     /* a link timeout's guarded request */
    struct io_uring_request *ready_next, *ready_previous;
    struct io_uring_request *ring_next, *ring_previous;
    struct io_uring_request *task_next, *task_previous;
    struct io_uring_request *defer_next, *defer_previous;
    balanced_tree_node_t     cancel_node;     /* in ring->cancelable by user_data */
    balanced_tree_node_t     timeout_node;    /* counted timeouts by completion_target */
    uint64_t                 completion_target;
    timer_event_t            timer;
    linux_wait_queue_t       timer_queue;     /* woken by the services thread when the timer expires */
} io_uring_request_t;

typedef struct io_uring_overflow {
    struct io_uring_cqe       completion;
    struct io_uring_overflow *next;
} io_uring_overflow_t;

typedef struct io_uring_file_table {
    open_file_t **files;
    uint64_t     *tags;                       /* NULL until a tag is registered */
    uint64_t     *used;                       /* bitmap, for IORING_FILE_INDEX_ALLOC */
    uint32_t      count;
    uint32_t      allocation_start, allocation_end, allocation_hint;
} io_uring_file_table_t;

/* A registered buffer: the user range requests are checked against and the physical pages pinned behind it. */
typedef struct io_uring_fixed_buffer {
    uint64_t address, length;
    uint64_t page_count;
    uint32_t references;                      /* the table's slot and every request transferring through it */
    uint64_t pages[];
} io_uring_fixed_buffer_t;

typedef struct io_uring_buffer_table {
    io_uring_fixed_buffer_t **buffers;
    uint64_t                 *tags;
    uint64_t                  pinned_pages;
    uint32_t                  count;
} io_uring_buffer_table_t;

typedef struct io_uring_ring {
    vnode_t                  memory_node;     /* what mmap maps; its last release frees the ring */
    open_file_t             *file;            /* the ring file; requests exist only while it does */
    io_uring_shared_t       *shared;
    struct io_uring_sqe     *submission_entries;
    uint32_t                *submission_array;   /* NULL with IORING_SETUP_NO_SQARRAY */
    uint64_t                 shared_physical, entries_physical;
    uint64_t                 shared_pages, entries_pages;
    uint32_t                 submission_entry_count, completion_entry_count;
    uint32_t                 setup_flags;
    uint64_t                 submitter_tid;   /* IORING_SETUP_SINGLE_ISSUER */
    uint32_t                 submission_head, completion_tail;
    uint64_t                 requests_submitted, requests_finished;
    uint64_t                 counted_completions;   /* CQEs of operations other than timeouts */
    uint8_t                  drain_active, drain_next, drain_disabled;
    uint8_t                  eventfd_async;   /* IORING_REGISTER_EVENTFD_ASYNC: a signal only for completions of worker requests */
    uint8_t                  worker_completion;   /* the CQE being posted belongs to a worker request */
    linux_wait_queue_t       waiters;         /* io_uring_enter sleepers and pollers of the ring file */
    io_uring_request_t      *requests;        /* every live request */
    io_uring_request_t      *defer_first, *defer_last;   /* held back by IOSQE_IO_DRAIN */
    balanced_tree_t          cancelable;      /* armed requests by user_data (async cancel, poll remove) */
    balanced_tree_t          counted_timeouts;
    balanced_tree_t          buffer_groups;
    io_uring_overflow_t     *overflow_first, *overflow_last;
    uint32_t                 overflow_count;
    io_uring_file_table_t    fixed_files;
    io_uring_buffer_table_t  fixed_buffers;
    open_file_t             *eventfd;
} io_uring_ring_t;

/* One operation (Linux io_issue_def). */
typedef struct io_uring_operation {
    uint8_t   needs_file, uses_ioprio, buffer_select;
    uint32_t  poll_events;                    /* what an operation that would block waits for */
    int     (*prepare)(io_uring_request_t *request);
    int64_t (*attempt)(io_uring_request_t *request);   /* one try of an operation that may wait (see io_uring_operations.c) */
    int64_t (*issue)(io_uring_request_t *request);
    int64_t (*retry)(io_uring_request_t *request);
} io_uring_operation_t;

extern const io_uring_operation_t io_uring_operations[OPERATION_COUNT];

/* io_uring.c */
void     io_uring_completion_post(io_uring_ring_t *ring, uint64_t user_data, int32_t result, uint32_t flags);
void     io_uring_request_ready(io_uring_request_t *request);
void     io_uring_ready_remove(io_uring_request_t *request);
io_uring_task_t *io_uring_task_current(void);
int      io_uring_is_ring_file(const open_file_t *file);

/* io_uring_submit.c */
int64_t  io_uring_submit(io_uring_ring_t *ring, uint32_t count);
void     io_uring_request_complete(io_uring_request_t *request, int64_t result);
void     io_uring_request_run(io_uring_request_t *request);
/* Ends a request without a CQE (the ring is being released). */
void     io_uring_request_finish(io_uring_request_t *request);
void     io_uring_timeouts_flush(io_uring_ring_t *ring);
void     io_uring_request_set_cancelable(io_uring_request_t *request);
int      io_uring_hook_add(io_uring_request_t *request, linux_wait_queue_t *queue);
/* Hooks the request onto the queues of its file's poll; the mask the file reported, or -ENOMEM. */
int      io_uring_request_arm(io_uring_request_t *request);
int64_t  io_uring_cancel(io_uring_ring_t *ring, const io_uring_request_t *cancel);
/* An armed request with user_data (and opcode, unless OPCODE_ANY), O(log n + equal keys). */
io_uring_request_t *io_uring_cancelable_find(io_uring_ring_t *ring, uint64_t user_data, uint32_t opcode);
void     io_uring_cancelable_remove(io_uring_request_t *request);

/* io_uring_operations.c: 1 when the result fails the chain (errors, short reads and writes, -ETIME). */
int      io_uring_request_failed(const io_uring_request_t *request, int64_t result);

/* io_uring_resources.c */
open_file_t *io_uring_fixed_file(io_uring_ring_t *ring, uint32_t index);
int64_t  io_uring_fixed_file_install(io_uring_ring_t *ring, open_file_t *file, uint32_t file_index);
int64_t  io_uring_fixed_file_remove(io_uring_ring_t *ring, uint32_t slot);
/* A counted reference to the registered buffer in the slot, or NULL. */
const io_uring_fixed_buffer_t *io_uring_fixed_buffer_acquire(io_uring_ring_t *ring, uint16_t index);
void     io_uring_fixed_buffer_release(const io_uring_fixed_buffer_t *buffer);
io_uring_provided_buffer_t *io_uring_buffer_select(io_uring_ring_t *ring, uint16_t group);
void     io_uring_buffer_recycle(io_uring_ring_t *ring, uint16_t group, io_uring_provided_buffer_t *buffer);
int64_t  io_uring_buffers_provide(io_uring_ring_t *ring, const struct io_uring_sqe *entry);
int64_t  io_uring_buffers_remove(io_uring_ring_t *ring, const struct io_uring_sqe *entry);
int64_t  io_uring_register_operation(io_uring_ring_t *ring, uint32_t opcode, uint64_t argument, uint32_t count);
void     io_uring_resources_release(io_uring_ring_t *ring);
