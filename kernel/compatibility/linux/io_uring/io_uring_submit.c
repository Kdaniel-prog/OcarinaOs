/* kernel/compatibility/linux/io_uring/io_uring_submit.c — io_uring submission, links, drain, completion and cancel (Linux io_uring.c, cancel.c). */
#include "io_uring_private.h"
#include "mm/heap/heap.h"
#include <stddef.h>

#define SUPPORTED_ENTRY_FLAGS (IOSQE_FIXED_FILE | IOSQE_IO_DRAIN | IOSQE_IO_LINK | IOSQE_IO_HARDLINK | IOSQE_ASYNC | \
                               IOSQE_BUFFER_SELECT | IOSQE_CQE_SKIP_SUCCESS)
#define LINK_FLAGS            (IOSQE_IO_LINK | IOSQE_IO_HARDLINK)

/* The link being assembled during one submission batch (Linux io_submit_link). */
typedef struct chain {
    io_uring_request_t *head, *tail;
} chain_t;

static void request_issue(io_uring_request_t *request);

/* ── Request lifetime ────────────────────────────────────────────────── */

static io_uring_request_t *request_allocate(io_uring_ring_t *ring, io_uring_task_t *task, const struct io_uring_sqe *entry) {
    io_uring_request_t *request = kmalloc(sizeof(io_uring_request_t));
    if (!request) return NULL;
    memory_set(request, 0, sizeof(*request));
    request->entry    = *entry;
    request->ring     = ring;
    request->task     = task;
    request->sequence = ring->requests_submitted++;
    request->expected = -1;
    request->worker   = (entry->flags & IOSQE_ASYNC) != 0;
    request->ring_next = ring->requests;
    if (ring->requests) ring->requests->ring_previous = request;
    ring->requests = request;
    request->task_previous = task->requests_last;
    if (task->requests_last) task->requests_last->task_next = request;
    else task->requests_first = request;
    task->requests_last = request;
    return request;
}

static void hooks_remove(io_uring_request_t *request) {
    while (request->hooks) {
        io_uring_hook_t *hook = request->hooks;
        request->hooks = hook->next;
        linux_wait_queue_remove(hook->queue, &hook->wait);
        kfree(hook);
    }
}

static void defer_remove(io_uring_request_t *request) {
    io_uring_ring_t *ring = request->ring;
    if (request->defer_previous) request->defer_previous->defer_next = request->defer_next;
    else ring->defer_first = request->defer_next;
    if (request->defer_next) request->defer_next->defer_previous = request->defer_previous;
    else ring->defer_last = request->defer_previous;
    request->deferred = 0;
}

static void lists_remove(io_uring_request_t *request) {
    io_uring_ring_t *ring = request->ring;
    io_uring_task_t *task = request->task;
    if (request->ring_previous) request->ring_previous->ring_next = request->ring_next;
    else ring->requests = request->ring_next;
    if (request->ring_next) request->ring_next->ring_previous = request->ring_previous;
    if (request->task_previous) request->task_previous->task_next = request->task_next;
    else task->requests_first = request->task_next;
    if (request->task_next) request->task_next->task_previous = request->task_previous;
    else task->requests_last = request->task_previous;
}

/* Takes the request off every list, queue, tree and timer; an unused selected buffer goes back to its group. */
static void request_unlink(io_uring_request_t *request) {
    if (request->timer_armed) {
        timer_event_cancel(&request->timer);
        linux_wait_queue_destroy(&request->timer_queue);
    }
    hooks_remove(request);
    if (request->ready) io_uring_ready_remove(request);
    if (request->cancelable) io_uring_cancelable_remove(request);
    if (request->in_timeout_tree) balanced_tree_remove(&request->ring->counted_timeouts, &request->timeout_node);
    if (request->deferred) defer_remove(request);
    if (request->selected_buffer) io_uring_buffer_recycle(request->ring, request->entry.buf_group, request->selected_buffer);
    lists_remove(request);
}

/* The file goes last: a request may hold its own ring's file, whose release frees the ring. */
static void request_free(io_uring_request_t *request) {
    open_file_t *file = request->file;
    kfree(request);
    if (file) open_file_release(file);
}

void io_uring_request_finish(io_uring_request_t *request) {
    request_unlink(request);
    request_free(request);
}

/* ── Hooks ───────────────────────────────────────────────────────────── */

/* Wake-up callback (Linux io_poll_wake): O(1); the operation runs later in the submitting process. */
static int request_hook_wake(linux_wait_entry_t *wait, int events) {
    io_uring_request_t *request = ((io_uring_hook_t *)wait)->request;
    if (!((uint32_t)events & (request->poll_events | ALWAYS_REPORTED))) return 0;
    io_uring_request_ready(request);
    return 1;
}

int io_uring_hook_add(io_uring_request_t *request, linux_wait_queue_t *queue) {
    io_uring_hook_t *hook = kmalloc(sizeof(io_uring_hook_t));
    if (!hook) return -ENOMEM;
    *hook = (io_uring_hook_t){ .wait = { .wake = request_hook_wake, .needs_kernel_lock = 1 }, .queue = queue, .request = request, .next = request->hooks };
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
    int error = io_uring_hook_add(registration->request, queue);
    if (error) registration->error = error;
}

/* Linux vfs_poll with io_poll_queue_proc: a file without a poll operation registers nothing and is always ready. */
int io_uring_request_arm(io_uring_request_t *request) {
    request_registration_t registration = { .table = { .register_queue = request_register_queue }, .request = request };
    open_file_t *file = request->file;
    int mask = file->operations->poll ? file->operations->poll(file, &registration.table) : POLLIN | POLLOUT;
    return registration.error ? registration.error : mask;
}

/* ── Cancelable requests by user_data ────────────────────────────────── */

void io_uring_request_set_cancelable(io_uring_request_t *request) {
    if (request->cancelable) return;
    request->cancelable = 1;
    balanced_tree_insert(&request->ring->cancelable, &request->cancel_node);
}

void io_uring_cancelable_remove(io_uring_request_t *request) {
    balanced_tree_remove(&request->ring->cancelable, &request->cancel_node);
    request->cancelable = 0;
}

/* Nodes with an equal key form a subtree around the first one the search meets. */
static io_uring_request_t *cancelable_search(balanced_tree_node_t *node, uint64_t user_data, uint32_t opcode) {
    while (node) {
        io_uring_request_t *request = BALANCED_TREE_ENTRY(node, io_uring_request_t, cancel_node);
        if (user_data != request->entry.user_data) { node = user_data < request->entry.user_data ? node->left : node->right; continue; }
        if (opcode == OPCODE_ANY || request->entry.opcode == opcode) return request;
        io_uring_request_t *found = cancelable_search(node->left, user_data, opcode);
        if (found) return found;
        node = node->right;
    }
    return NULL;
}

io_uring_request_t *io_uring_cancelable_find(io_uring_ring_t *ring, uint64_t user_data, uint32_t opcode) {
    return cancelable_search(ring->cancelable.root, user_data, opcode);
}

/* ── Completion ──────────────────────────────────────────────────────── */

/* Counted timeouts whose completion count was reached complete with 0, smallest target first. */
void io_uring_timeouts_flush(io_uring_ring_t *ring) {
    for (balanced_tree_node_t *node; (node = balanced_tree_first(&ring->counted_timeouts)); ) {
        io_uring_request_t *request = BALANCED_TREE_ENTRY(node, io_uring_request_t, timeout_node);
        if (request->completion_target > ring->counted_completions) return;
        io_uring_request_complete(request, 0);
    }
}

/* Linux io_fail_links: the rest of a chain completes with -ECANCELED (or its own submission error), silently after a
   failed IOSQE_CQE_SKIP_SUCCESS request. */
static void chain_fail(io_uring_request_t *request, int quiet) {
    while (request) {
        io_uring_request_t *next = request->link_next;
        if (request->link_timeout) chain_fail(request->link_timeout, quiet);
        io_uring_ring_t *ring = request->ring;
        uint64_t user_data = request->entry.user_data;
        int32_t result = request->failure ? request->failure : -ECANCELED;
        request_unlink(request);
        if (!quiet) io_uring_completion_post(ring, user_data, result, 0);
        ring->requests_finished++;
        request_free(request);
        request = next;
    }
}

/* Deferred requests start in order once everything submitted before them finished (Linux io_queue_deferred). */
static void deferred_start(io_uring_ring_t *ring) {
    while (ring->defer_first && ring->requests_finished >= ring->defer_first->sequence) {
        io_uring_request_t *request = ring->defer_first;
        defer_remove(request);
        io_uring_request_ready(request);
    }
}

/* Posts the CQE (none for a successful IOSQE_CQE_SKIP_SUCCESS request), then starts or fails the next chain member. */
void io_uring_request_complete(io_uring_request_t *request, int64_t result) {
    if (result == -ERESTARTSYS) result = -EINTR;   /* a CQE cannot restart its operation */
    io_uring_ring_t *ring = request->ring;
    io_uring_request_t *guard = request->link_timeout;
    if (request->link_target) request->link_target->link_timeout = NULL;
    if (guard) {
        request->link_timeout = NULL;
        guard->link_target    = NULL;
        io_uring_request_complete(guard, -ECANCELED);
    }
    int failed   = io_uring_request_failed(request, result);
    int skipped  = (request->entry.flags & IOSQE_CQE_SKIP_SUCCESS) != 0;
    int hardlink = (request->entry.flags & IOSQE_IO_HARDLINK) != 0;
    io_uring_request_t *next = request->link_next;
    uint64_t user_data = request->entry.user_data;
    uint32_t flags = request->completion_flags;
    if (request->entry.opcode == IORING_OP_TIMEOUT && result == -ETIME) ring->counted_completions--;   /* fired timeouts do not count */
    request_unlink(request);
    ring->worker_completion = request->worker;
    if (!skipped || failed) io_uring_completion_post(ring, user_data, (int32_t)result, flags);
    else if (request->entry.opcode == IORING_OP_TIMEOUT && result == -ETIME) ring->counted_completions++;
    ring->worker_completion = 0;
    ring->requests_finished++;
    if (next && ((failed && !hardlink) || request->task->exiting)) chain_fail(next, skipped && failed);
    else if (next) io_uring_request_ready(next);
    deferred_start(ring);
    request_free(request);
}

/* A ready request starts, or runs its operation again after a wake-up. */
void io_uring_request_run(io_uring_request_t *request) {
    if (!request->issued) { request_issue(request); return; }
    int64_t result = io_uring_operations[request->entry.opcode].retry(request);
    if (result != REQUEST_ARMED) io_uring_request_complete(request, result);
}

/* ── Issue ───────────────────────────────────────────────────────────── */

/* The fixed file or the descriptor's file, with a reference either way. */
static open_file_t *request_file_reference(const io_uring_request_t *request) {
    int32_t fd = request->entry.fd;
    if (!(request->entry.flags & IOSQE_FIXED_FILE)) return fd_get_reference(fd_table_current(), fd);
    open_file_t *file = io_uring_fixed_file(request->ring, (uint32_t)fd);
    if (file) open_file_retain(file);
    return file;
}

static int request_file_assign(io_uring_request_t *request) {
    open_file_t *file = request_file_reference(request);
    if (file && io_uring_is_ring_file(file) && file->private_data == request->ring) {   /* a ring waiting on itself never ends */
        open_file_release(file);
        file = NULL;
    }
    if (!file) return -EBADF;
    request->file = file;
    return 0;
}

/* Linux io_issue_sqe; the file is looked up now (IORING_FEAT_LINKED_FILE), a waiting request arms its link timeout. */
static void request_issue(io_uring_request_t *request) {
    request->issued = 1;
    if (request->failure) { io_uring_request_complete(request, request->failure); return; }
    const io_uring_operation_t *operation = &io_uring_operations[request->entry.opcode];
    if (operation->needs_file && request_file_assign(request) < 0) { io_uring_request_complete(request, -EBADF); return; }
    int64_t result = operation->issue(request);
    if (result != REQUEST_ARMED) { io_uring_request_complete(request, result); return; }
    io_uring_request_set_cancelable(request);
    io_uring_request_t *guard = request->link_timeout;
    if (!guard) return;
    guard->issued = 1;
    result = io_uring_operations[IORING_OP_LINK_TIMEOUT].issue(guard);
    if (result != REQUEST_ARMED) io_uring_request_complete(guard, result);
}

static void defer_append(io_uring_ring_t *ring, io_uring_request_t *request) {
    request->deferred       = 1;
    request->defer_next     = NULL;
    request->defer_previous = ring->defer_last;
    if (ring->defer_last) ring->defer_last->defer_next = request;
    else ring->defer_first = request;
    ring->defer_last = request;
}

/* Linux io_drain_req: while a drain is active, a request waits until everything submitted before it finished. */
static void chain_queue(io_uring_ring_t *ring, io_uring_request_t *head) {
    if (!ring->drain_active) { request_issue(head); return; }
    if (ring->defer_first || ring->requests_finished < head->sequence) { defer_append(ring, head); return; }
    if (!head->drain) ring->drain_active = 0;
    request_issue(head);
}

/* ── Submission ──────────────────────────────────────────────────────── */

/* Linux io_init_req_drain: a drain inside a link drains its head and the next request after the link. */
static int request_drain_initialize(io_uring_ring_t *ring, io_uring_request_t *request, io_uring_request_t *head) {
    if (request->entry.flags & IOSQE_CQE_SKIP_SUCCESS) ring->drain_disabled = 1;
    if (request->entry.flags & IOSQE_IO_DRAIN) {
        if (ring->drain_disabled) return -EOPNOTSUPP;
        ring->drain_active = 1;
        if (head) { head->drain = 1; ring->drain_next = 1; }
        else request->drain = 1;
    }
    if (ring->drain_next && !head) {
        ring->drain_next   = 0;
        ring->drain_active = 1;
        request->drain     = 1;
    }
    return 0;
}

/* Linux io_init_req: flags, opcode and personality, then the operation's own field checks. */
static int request_initialize(io_uring_ring_t *ring, io_uring_request_t *request, const chain_t *chain) {
    const struct io_uring_sqe *entry = &request->entry;
    if (entry->opcode >= OPERATION_COUNT || !io_uring_operations[entry->opcode].issue) return -EINVAL;
    if (entry->flags & ~SUPPORTED_ENTRY_FLAGS) return -EINVAL;
    const io_uring_operation_t *operation = &io_uring_operations[entry->opcode];
    if ((entry->flags & IOSQE_BUFFER_SELECT) && !operation->buffer_select) return -EOPNOTSUPP;
    int error = request_drain_initialize(ring, request, chain->head);
    if (error) return error;
    if ((entry->ioprio && !operation->uses_ioprio) || entry->personality) return -EINVAL;
    if (entry->opcode == IORING_OP_LINK_TIMEOUT && (!chain->head || chain->tail->link_timeout)) return -EINVAL;
    return operation->prepare ? operation->prepare(request) : 0;
}

/* Linux io_submit_fail_init: the chain keeps assembling and fails as a whole; a request that ends it stops the batch. */
static int request_submit_failed(io_uring_ring_t *ring, chain_t *chain, io_uring_request_t *request, int error) {
    request->failure = error;
    if (chain->head && !chain->head->failure) chain->head->failure = -ECANCELED;
    if (chain->head) { chain->tail->link_next = request; chain->tail = request; }
    else chain->head = chain->tail = request;
    if (request->entry.flags & LINK_FLAGS) return 0;
    io_uring_request_t *head = chain->head;
    *chain = (chain_t){ 0 };
    chain_queue(ring, head);
    return error;
}

/* Adds the request to the open chain (a link timeout guards the chain's last request) or queues it. */
static int request_submit(io_uring_ring_t *ring, chain_t *chain, io_uring_request_t *request) {
    int error = request_initialize(ring, request, chain);
    if (error) return request_submit_failed(ring, chain, request, error);
    int linked = (request->entry.flags & LINK_FLAGS) != 0;
    if (request->entry.opcode == IORING_OP_LINK_TIMEOUT) {
        chain->tail->link_timeout = request;
        request->link_target      = chain->tail;
    } else if (chain->head) {
        chain->tail->link_next = request;
        chain->tail            = request;
    } else if (linked) {
        chain->head = chain->tail = request;
    } else {
        chain_queue(ring, request);
        return 0;
    }
    if (linked) return 0;
    io_uring_request_t *head = chain->head;
    *chain = (chain_t){ 0 };
    chain_queue(ring, head);
    return 0;
}

/* Linux io_submit_sqes: a bad SQ index is dropped and ends the batch, a failed request too (unless SUBMIT_ALL). */
int64_t io_uring_submit(io_uring_ring_t *ring, uint32_t count) {
    io_uring_task_t *task = io_uring_task_current();
    if (!task) return -ENOMEM;
    uint32_t available = __atomic_load_n(&ring->shared->submission_tail, __ATOMIC_ACQUIRE) - ring->submission_head;
    if (available > ring->submission_entry_count) available = ring->submission_entry_count;
    if (count > available) count = available;
    uint32_t submitted = 0, mask = ring->submission_entry_count - 1;
    int exhausted = 0;
    chain_t chain = { 0 };
    while (submitted < count) {
        uint32_t slot  = ring->submission_head & mask;
        uint32_t index = ring->submission_array ? __atomic_load_n(&ring->submission_array[slot], __ATOMIC_RELAXED) : slot;
        if (index >= ring->submission_entry_count) { ring->submission_head++; ring->shared->submission_dropped++; break; }
        io_uring_request_t *request = request_allocate(ring, task, &ring->submission_entries[index]);
        if (!request) { exhausted = 1; break; }
        ring->submission_head++;
        submitted++;
        if (request_submit(ring, &chain, request) && !(ring->setup_flags & IORING_SETUP_SUBMIT_ALL)) break;
    }
    if (chain.head) chain_queue(ring, chain.head);
    __atomic_store_n(&ring->shared->submission_head, ring->submission_head, __ATOMIC_RELEASE);
    return submitted || !exhausted ? (int64_t)submitted : -EAGAIN;
}

/* ── Async cancel (Linux io_async_cancel, io_cancel_req_match) ───────── */

typedef struct cancel_match {
    uint32_t     flags;
    uint64_t     user_data;
    uint32_t     opcode;
    open_file_t *file;
} cancel_match_t;

static int cancel_matches(const io_uring_request_t *request, const cancel_match_t *match) {
    if (!request->cancelable) return 0;
    if (match->flags & IORING_ASYNC_CANCEL_ANY) return 1;
    if ((match->flags & IORING_ASYNC_CANCEL_FD) && request->file != match->file) return 0;
    if ((match->flags & IORING_ASYNC_CANCEL_OP) && request->entry.opcode != match->opcode) return 0;
    int by_user_data = (match->flags & IORING_ASYNC_CANCEL_USERDATA) || !(match->flags & (IORING_ASYNC_CANCEL_FD | IORING_ASYNC_CANCEL_OP));
    return !by_user_data || request->entry.user_data == match->user_data;
}

/* Walks every live request; a marker node keeps the walk valid while completions free other requests. */
static int64_t cancel_scan(io_uring_ring_t *ring, const cancel_match_t *match, int all) {
    int64_t canceled = 0;
    io_uring_request_t marker = { .ring = ring };
    for (io_uring_request_t *request = ring->requests; request; ) {
        if (!cancel_matches(request, match)) { request = request->ring_next; continue; }
        marker.ring_previous = request;
        marker.ring_next     = request->ring_next;
        if (marker.ring_next) marker.ring_next->ring_previous = &marker;
        request->ring_next = &marker;
        io_uring_request_complete(request, -ECANCELED);
        canceled++;
        request = marker.ring_next;
        if (marker.ring_previous) marker.ring_previous->ring_next = marker.ring_next;
        else ring->requests = marker.ring_next;
        if (marker.ring_next) marker.ring_next->ring_previous = marker.ring_previous;
        if (!all) break;
    }
    return canceled;
}

/* 0 or, with IORING_ASYNC_CANCEL_ALL or ANY, the number canceled; -ENOENT when nothing matched. */
int64_t io_uring_cancel(io_uring_ring_t *ring, const io_uring_request_t *cancel) {
    const struct io_uring_sqe *entry = &cancel->entry;
    cancel_match_t match = { .flags = entry->cancel_flags, .user_data = entry->addr, .opcode = entry->len };
    int all = (match.flags & (IORING_ASYNC_CANCEL_ALL | IORING_ASYNC_CANCEL_ANY)) != 0;
    if (match.flags & IORING_ASYNC_CANCEL_FD) {
        int fixed = (match.flags & IORING_ASYNC_CANCEL_FD_FIXED) || (entry->flags & IOSQE_FIXED_FILE);
        match.file = fixed ? io_uring_fixed_file(ring, (uint32_t)entry->fd) : fd_get_reference(fd_table_current(), entry->fd);
        if (!match.file) return -EBADF;
        if (!fixed) open_file_release(match.file);   /* compared by address only, never followed */
    }
    int64_t canceled = 0;
    if (!(match.flags & (IORING_ASYNC_CANCEL_ANY | IORING_ASYNC_CANCEL_FD | IORING_ASYNC_CANCEL_OP))) {
        for (io_uring_request_t *request; (request = io_uring_cancelable_find(ring, match.user_data, OPCODE_ANY)); ) {
            io_uring_request_complete(request, -ECANCELED);
            canceled++;
            if (!all) break;
        }
    } else {
        canceled = cancel_scan(ring, &match, all);
    }
    if (!canceled) return -ENOENT;
    return all ? canceled : 0;
}
