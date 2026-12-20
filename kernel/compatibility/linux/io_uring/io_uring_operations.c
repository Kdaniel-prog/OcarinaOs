/* kernel/compatibility/linux/io_uring/io_uring_operations.c — the io_uring operations (Linux io_uring/rw.c, net.c, poll.c, timeout.c, ...); see docs/kernel/linux-abi.md. */
#include "io_uring_private.h"
#include "compatibility/linux/network/socket.h"
#include "mm/heap/heap.h"
#include "mm/virtual/user_memory.h"
#include "hal/platform/time/system_timer.h"
#include <stddef.h>

#define CURRENT_POSITION        UINT64_MAX               /* sqe->off of reads and writes: use the file position */
#define POLL_EVENTS_MASK        0xFFFF                   /* poll32_events: POLL* bits; EPOLL* flags sit above */
#define MULTISHOT_ROUNDS        32                       /* successes in one run before the request yields (Linux MULTISHOT_MAX_RETRY) */
#define ACCEPT_FLAGS            (SOCK_CLOEXEC | SOCK_NONBLOCK)
#define SUPPORTED_RW_FLAGS      (RWF_HIPRI | RWF_NOWAIT)
#define SUPPORTED_TIMEOUT_FLAGS (IORING_TIMEOUT_ABS | IORING_TIMEOUT_BOOTTIME | IORING_TIMEOUT_REALTIME | IORING_TIMEOUT_ETIME_SUCCESS)
#define LINK_TIMEOUT_FLAGS      (IORING_TIMEOUT_ABS | IORING_TIMEOUT_BOOTTIME | IORING_TIMEOUT_REALTIME)
#define CANCEL_FLAGS            (IORING_ASYNC_CANCEL_ALL | IORING_ASYNC_CANCEL_FD | IORING_ASYNC_CANCEL_ANY | \
                                 IORING_ASYNC_CANCEL_FD_FIXED | IORING_ASYNC_CANCEL_USERDATA | IORING_ASYNC_CANCEL_OP)

typedef struct user_buffer {
    uint64_t address;
    uint64_t length;
} user_buffer_t;

static int64_t transfer_issue(io_uring_request_t *request);
static int64_t transfer_run(io_uring_request_t *request);

/* ── Results ─────────────────────────────────────────────────────────── */

/* Errors, short reads and writes, and -ETIME (unless IORING_TIMEOUT_ETIME_SUCCESS) break the rest of a link. */
int io_uring_request_failed(const io_uring_request_t *request, int64_t result) {
    if (result < 0)
        return !(request->entry.opcode == IORING_OP_TIMEOUT && result == -ETIME && (request->entry.timeout_flags & IORING_TIMEOUT_ETIME_SUCCESS));
    return request->expected >= 0 && result < request->expected;
}

/* -EAGAIN, or a connect still in progress: wait for readiness and run the operation again. */
static int would_block(io_uring_request_t *request, int64_t result) {
    if (request->entry.opcode == IORING_OP_CONNECT && result == -EINPROGRESS) request->connect_in_progress = 1;
    return result == -EAGAIN || (request->connect_in_progress && (result == -EINPROGRESS || result == -EALREADY));
}

/* A connect that was in progress succeeded once connect reports -EISCONN (Linux io_connect reads sock_error). */
static int64_t result_translate(const io_uring_request_t *request, int64_t result) {
    return request->connect_in_progress && result == -EISCONN ? 0 : result;
}

static int64_t file_offset(const io_uring_request_t *request) {
    uint64_t offset = request->entry.off;
    return offset == CURRENT_POSITION || !open_file_seekable(request->file) ? -1 : (int64_t)offset;   /* streams ignore the offset */
}

/* ── Buffers: fixed, selected from a group, or the one in the entry ──── */

/* Linux io_buffer_select: a length in the entry only shortens the selected buffer. */
static int buffer_resolve(io_uring_request_t *request, user_buffer_t *buffer) {
    const struct io_uring_sqe *entry = &request->entry;
    *buffer = (user_buffer_t){ .address = entry->addr, .length = entry->len };
    if (!(entry->flags & IOSQE_BUFFER_SELECT)) return 0;
    io_uring_provided_buffer_t *selected = io_uring_buffer_select(request->ring, entry->buf_group);
    if (!selected) return -ENOBUFS;
    request->selected_buffer = selected;
    buffer->address = selected->address;
    if (!entry->len || entry->len > selected->length) buffer->length = selected->length;
    return 0;
}

/* A used buffer goes to the CQE (flags and id), a buffer of a failed or waiting try back to its group. */
static void buffer_finish(io_uring_request_t *request, int64_t result) {
    io_uring_provided_buffer_t *selected = request->selected_buffer;
    if (!selected) return;
    request->selected_buffer = NULL;
    if (result < 0) { io_uring_buffer_recycle(request->ring, request->entry.buf_group, selected); return; }
    request->completion_flags = IORING_CQE_F_BUFFER | ((uint32_t)selected->identifier << IORING_CQE_BUFFER_SHIFT);
    kfree(selected);
}

static int64_t buffered_call(io_uring_request_t *request, int64_t (*transfer)(io_uring_request_t *, const user_buffer_t *)) {
    user_buffer_t buffer;
    int error = buffer_resolve(request, &buffer);
    if (error) return error;
    int64_t result = transfer(request, &buffer);
    buffer_finish(request, result);
    return result;
}

/* ── Attempts: one try of an operation, without sleeping when the caller asks for it ── */

static int64_t read_transfer(io_uring_request_t *request, const user_buffer_t *buffer) {
    request->expected = (int64_t)buffer->length;
    return open_file_read_user(request->file, buffer->address, buffer->length, file_offset(request));
}

static int64_t write_transfer(io_uring_request_t *request, const user_buffer_t *buffer) {
    request->expected = (int64_t)buffer->length;
    return open_file_write_user(request->file, buffer->address, buffer->length, file_offset(request));
}

static int64_t receive_transfer(io_uring_request_t *request, const user_buffer_t *buffer) {
    uint64_t flags = request->entry.msg_flags;
    if (flags & MSG_WAITALL) request->expected = (int64_t)buffer->length;
    return socket_receive(&(socket_transfer_t){ request->file, buffer->address, buffer->length, flags });
}

/* ── Registered buffers: the transfer goes straight to the pinned pages ── */

typedef struct pinned_range {
    const io_uring_fixed_buffer_t *buffer;
    uint64_t                       first_byte;   /* offset of the range in the first pinned page */
} pinned_range_t;

/* The pinned memory at position, at most to the end of its page: the piece length goes to *length. */
static uint8_t *pinned_piece(const void *context, uint64_t position, uint64_t count, uint64_t *length) {
    const pinned_range_t *range = context;
    uint64_t byte = range->first_byte + position;
    uint64_t in_page = byte % USER_PAGE_SIZE;
    *length = USER_PAGE_SIZE - in_page < count ? USER_PAGE_SIZE - in_page : count;
    return (uint8_t *)phys_to_virt(range->buffer->pages[byte / USER_PAGE_SIZE]) + in_page;
}

static int pinned_copy_out(const void *context, uint64_t position, const void *source, uint64_t count) {
    for (uint64_t done = 0, length; done < count; done += length) {
        uint8_t *memory = pinned_piece(context, position + done, count - done, &length);
        memory_copy(memory, (const uint8_t *)source + done, length);
    }
    return 0;
}

static int pinned_copy_in(const void *context, uint64_t position, void *destination, uint64_t count) {
    for (uint64_t done = 0, length; done < count; done += length) {
        const uint8_t *memory = pinned_piece(context, position + done, count - done, &length);
        memory_copy((uint8_t *)destination + done, memory, length);
    }
    return 0;
}

/* Linux io_import_fixed: the range must lie inside the registered buffer (-EFAULT otherwise, also for an empty slot). */
static const io_uring_fixed_buffer_t *fixed_buffer_acquire(const io_uring_request_t *request) {
    const struct io_uring_sqe *entry = &request->entry;
    const io_uring_fixed_buffer_t *buffer = io_uring_fixed_buffer_acquire(request->ring, entry->buf_index);
    if (!buffer) return NULL;
    if (entry->addr >= buffer->address && entry->len <= buffer->length && entry->addr - buffer->address <= buffer->length - entry->len) return buffer;
    io_uring_fixed_buffer_release(buffer);
    return NULL;
}

/* A bad registered buffer fails at issue, before the request waits for its file. */
static int fixed_buffer_check(const io_uring_request_t *request) {
    uint8_t opcode = request->entry.opcode;
    if (opcode != IORING_OP_READ_FIXED && opcode != IORING_OP_WRITE_FIXED) return 0;
    const io_uring_fixed_buffer_t *buffer = fixed_buffer_acquire(request);
    if (!buffer) return -EFAULT;
    io_uring_fixed_buffer_release(buffer);
    return 0;
}

static int64_t fixed_transfer(io_uring_request_t *request, int writing) {
    const struct io_uring_sqe *entry = &request->entry;
    const io_uring_fixed_buffer_t *buffer = fixed_buffer_acquire(request);
    if (!buffer) return -EFAULT;
    pinned_range_t range = { buffer, (buffer->address & (USER_PAGE_SIZE - 1)) + (entry->addr - buffer->address) };
    transfer_memory_t memory = { pinned_copy_out, pinned_copy_in, &range };
    request->expected = (int64_t)entry->len;
    int64_t result = writing ? open_file_write_memory(request->file, &memory, entry->len, file_offset(request))
                             : open_file_read_memory(request->file, &memory, entry->len, file_offset(request));
    io_uring_fixed_buffer_release(buffer);
    return result;
}

static int64_t read_fixed_attempt(io_uring_request_t *request)  { return fixed_transfer(request, 0); }
static int64_t write_fixed_attempt(io_uring_request_t *request) { return fixed_transfer(request, 1); }

static int64_t read_attempt(io_uring_request_t *request)  { return buffered_call(request, read_transfer); }
static int64_t write_attempt(io_uring_request_t *request) { return buffered_call(request, write_transfer); }
static int64_t receive_attempt(io_uring_request_t *request) { return buffered_call(request, receive_transfer); }

/* Linux io_sendmsg_prep: a closed peer reports -EPIPE, never SIGPIPE. */
static int64_t send_attempt(io_uring_request_t *request) {
    const struct io_uring_sqe *entry = &request->entry;
    return socket_send(&(socket_transfer_t){ request->file, entry->addr, entry->len, entry->msg_flags | MSG_NOSIGNAL });
}

static int64_t vector_attempt(io_uring_request_t *request) {
    const struct io_uring_sqe *entry = &request->entry;
    int writing = entry->opcode == IORING_OP_WRITEV;
    vector_request_t vector = { .vector_address = entry->addr, .count = entry->len, .writing = writing, .offset = file_offset(request) };
    int64_t result = open_file_vector_transfer(request->file, &vector);
    request->expected = (int64_t)vector.requested;
    return result;
}

static int64_t connect_attempt(io_uring_request_t *request) {
    return socket_connect(request->file, request->entry.addr, request->entry.addr2);
}

/* The new connection becomes a descriptor, or a fixed file when the entry names a slot. */
static int64_t accept_attempt(io_uring_request_t *request) {
    const struct io_uring_sqe *entry = &request->entry;
    open_file_t *accepted;
    int64_t result = socket_accept(request->file, &(socket_accept_t){ entry->addr, entry->addr2, entry->accept_flags }, &accepted);
    if (result < 0) return result;
    if (!entry->file_index) return fd_install_current(accepted, (entry->accept_flags & SOCK_CLOEXEC) != 0);
    result = io_uring_fixed_file_install(request->ring, accepted, entry->file_index);
    open_file_release(accepted);
    return result;
}

static int64_t attempt_nonblocking(io_uring_request_t *request) {
    linux_thread_t *self = linux_current_thread();
    self->call_nonblocking = 1;
    int64_t result = io_uring_operations[request->entry.opcode].attempt(request);
    self->call_nonblocking = 0;
    return result;
}

/* A file that registered no wait queue cannot wake the request: the call blocks the submitter (Linux io-wq). */
static int64_t attempt_blocking(io_uring_request_t *request) {
    request->worker = 1;
    return result_translate(request, io_uring_operations[request->entry.opcode].attempt(request));
}

/* ── Waiting transfers: read, write, accept, connect, send, recv ─────── */

static void multishot_post(io_uring_request_t *request, int64_t result) {
    io_uring_completion_post(request->ring, request->entry.user_data, (int32_t)result, request->completion_flags | IORING_CQE_F_MORE);
    request->completion_flags = 0;
}

static int multishot_continues(const io_uring_request_t *request, int64_t result) {
    if (!request->multishot) return 0;
    return request->entry.opcode == IORING_OP_RECV ? result > 0 : result >= 0;
}

/* Runs the operation until it would block; a multishot operation posts a CQE for each success and keeps going. */
static int64_t transfer_run(io_uring_request_t *request) {
    for (uint32_t round = 0; round < MULTISHOT_ROUNDS; round++) {
        int64_t result = attempt_nonblocking(request);
        if (would_block(request, result)) return REQUEST_ARMED;
        result = result_translate(request, result);
        if (!multishot_continues(request, result)) return result;
        multishot_post(request, result);
    }
    io_uring_request_ready(request);
    return REQUEST_ARMED;
}

/* RWF_NOWAIT and MSG_DONTWAIT ask for -EAGAIN instead of a wait (Linux REQ_F_NOWAIT). */
static int request_no_wait(const io_uring_request_t *request) {
    switch (request->entry.opcode) {
    case IORING_OP_READ: case IORING_OP_WRITE: case IORING_OP_READV: case IORING_OP_WRITEV:
    case IORING_OP_READ_FIXED: case IORING_OP_WRITE_FIXED:
        return (request->entry.rw_flags & RWF_NOWAIT) != 0;
    case IORING_OP_SEND: case IORING_OP_RECV:
        return (request->entry.msg_flags & MSG_DONTWAIT) != 0;
    default:
        return 0;
    }
}

/* Hooks the request onto its file's wait queues and runs it again at the first wake-up (Linux io_arm_poll_handler). */
static int64_t request_wait(io_uring_request_t *request) {
    int mask = io_uring_request_arm(request);
    if (mask < 0) return mask;
    if (!request->hooks) return attempt_blocking(request);
    if (mask & (int)(request->poll_events | ALWAYS_REPORTED)) io_uring_request_ready(request);
    return REQUEST_ARMED;
}

/* Linux fast poll: try without sleeping, else wait on the file's queues instead of blocking the caller. */
static int64_t transfer_issue(io_uring_request_t *request) {
    uint8_t opcode = request->entry.opcode;
    int error = fixed_buffer_check(request);
    if (error) return error;
    request->poll_events = io_uring_operations[opcode].poll_events;
    int poll_first = (opcode == IORING_OP_SEND || opcode == IORING_OP_RECV) && (request->entry.ioprio & IORING_RECVSEND_POLL_FIRST);
    if (!poll_first && (opcode == IORING_OP_CONNECT || (file_poll(request->file) & (int)(request->poll_events | ALWAYS_REPORTED)))) {
        int64_t result = transfer_run(request);
        if (result != REQUEST_ARMED) return result;
    }
    return request_no_wait(request) ? -EAGAIN : request_wait(request);
}

/* ── Prepare: the field checks of the Linux *_prep functions ─────────── */

static int offset_valid(const struct io_uring_sqe *entry) {
    return entry->off == CURRENT_POSITION || (int64_t)entry->off >= 0;
}

static int read_write_prepare(io_uring_request_t *request) {
    const struct io_uring_sqe *entry = &request->entry;
    if (entry->rw_flags & ~SUPPORTED_RW_FLAGS) return -EOPNOTSUPP;
    return offset_valid(entry) ? 0 : -EINVAL;
}

static int send_receive_prepare(io_uring_request_t *request) {
    const struct io_uring_sqe *entry = &request->entry;
    int receiving = entry->opcode == IORING_OP_RECV;
    uint32_t allowed = IORING_RECVSEND_POLL_FIRST | (receiving ? IORING_RECV_MULTISHOT : 0);
    if (entry->addr2 || entry->file_index || (entry->ioprio & ~allowed)) return -EINVAL;
    if (!(entry->ioprio & IORING_RECV_MULTISHOT)) return 0;
    request->multishot = 1;
    if (!(entry->flags & IOSQE_BUFFER_SELECT) || entry->len || (entry->msg_flags & MSG_WAITALL) || (entry->flags & IOSQE_CQE_SKIP_SUCCESS)) return -EINVAL;
    return 0;
}

static int accept_prepare(io_uring_request_t *request) {
    const struct io_uring_sqe *entry = &request->entry;
    if (entry->len || entry->buf_index || (entry->ioprio & ~IORING_ACCEPT_MULTISHOT) || (entry->accept_flags & ~ACCEPT_FLAGS)) return -EINVAL;
    if (entry->file_index && (entry->accept_flags & SOCK_CLOEXEC)) return -EINVAL;
    if (!(entry->ioprio & IORING_ACCEPT_MULTISHOT)) return 0;
    request->multishot = 1;
    if ((entry->accept_flags & SOCK_NONBLOCK) || (entry->flags & IOSQE_CQE_SKIP_SUCCESS)) return -EINVAL;
    return entry->file_index && entry->file_index != IORING_FILE_INDEX_ALLOC ? -EINVAL : 0;
}

static int connect_prepare(io_uring_request_t *request) {
    const struct io_uring_sqe *entry = &request->entry;
    return entry->len || entry->buf_index || entry->rw_flags || entry->file_index ? -EINVAL : 0;
}

static int fsync_prepare(io_uring_request_t *request) {
    const struct io_uring_sqe *entry = &request->entry;
    return entry->addr || entry->buf_index || entry->file_index || (entry->fsync_flags & ~IORING_FSYNC_DATASYNC) ? -EINVAL : 0;
}

static int nop_prepare(io_uring_request_t *request) { return request->entry.rw_flags ? -EINVAL : 0; }

static int64_t nop_issue(io_uring_request_t *request) { (void)request; return 0; }

static int64_t fsync_issue(io_uring_request_t *request) { return open_file_sync(request->file); }

/* ── Close, cancel, buffers ──────────────────────────────────────────── */

static int close_prepare(io_uring_request_t *request) {
    const struct io_uring_sqe *entry = &request->entry;
    if (entry->off || entry->addr || entry->len || entry->rw_flags || entry->buf_index) return -EINVAL;
    if (entry->flags & IOSQE_FIXED_FILE) return -EBADF;
    return entry->file_index && entry->fd ? -EINVAL : 0;
}

/* Linux io_close: a fixed slot or a descriptor; an io_uring descriptor cannot be closed through a ring. */
static int64_t close_issue(io_uring_request_t *request) {
    const struct io_uring_sqe *entry = &request->entry;
    if (entry->file_index) return io_uring_fixed_file_remove(request->ring, entry->file_index - 1);
    fd_table_t *files = fd_table_current_reference();
    open_file_t *file = fd_get_reference(files, entry->fd);
    int ring_file = file && io_uring_is_ring_file(file);
    if (file) open_file_release(file);
    int64_t result = !file || ring_file ? -EBADF : fd_close(files, entry->fd);
    if (files) fd_table_release(files);
    return result;
}

static int cancel_prepare(io_uring_request_t *request) {
    const struct io_uring_sqe *entry = &request->entry;
    uint32_t flags = entry->cancel_flags;
    if (entry->flags & (IOSQE_FIXED_FILE | IOSQE_BUFFER_SELECT)) return -EINVAL;
    if (entry->off || entry->splice_fd_in || (flags & ~CANCEL_FLAGS)) return -EINVAL;
    if ((flags & (IORING_ASYNC_CANCEL_FD | IORING_ASYNC_CANCEL_OP)) && (flags & IORING_ASYNC_CANCEL_ANY)) return -EINVAL;
    return 0;
}

static int64_t cancel_issue(io_uring_request_t *request) { return io_uring_cancel(request->ring, request); }

static int64_t provide_buffers_issue(io_uring_request_t *request) { return io_uring_buffers_provide(request->ring, &request->entry); }

static int64_t remove_buffers_issue(io_uring_request_t *request) { return io_uring_buffers_remove(request->ring, &request->entry); }

/* ── Poll ────────────────────────────────────────────────────────────── */

static int poll_add_prepare(io_uring_request_t *request) {
    const struct io_uring_sqe *entry = &request->entry;
    if (entry->buf_index || entry->off || entry->addr || (entry->len & ~IORING_POLL_ADD_MULTI)) return -EINVAL;
    request->multishot = (entry->len & IORING_POLL_ADD_MULTI) != 0;
    return request->multishot && (entry->flags & IOSQE_CQE_SKIP_SUCCESS) ? -EINVAL : 0;
}

static int poll_hit(const io_uring_request_t *request) {
    return file_poll(request->file) & (int)(request->poll_events | ALWAYS_REPORTED);
}

/* A ready poll completes with the mask, or with F_MORE when multishot; the hooks stay for the next event. */
static int64_t poll_report(io_uring_request_t *request, int hit) {
    if (!request->multishot) return hit;
    multishot_post(request, hit);
    return REQUEST_ARMED;
}

static int64_t poll_add_issue(io_uring_request_t *request) {
    request->poll_events = request->entry.poll32_events & POLL_EVENTS_MASK;
    int mask = io_uring_request_arm(request);
    if (mask < 0) return mask;
    int hit = mask & (int)(request->poll_events | ALWAYS_REPORTED);
    if (!request->hooks) return hit;   /* a file without a wait queue is polled once */
    return hit ? poll_report(request, hit) : REQUEST_ARMED;
}

static int64_t poll_add_retry(io_uring_request_t *request) {
    int hit = poll_hit(request);
    return hit ? poll_report(request, hit) : REQUEST_ARMED;
}

static int poll_remove_prepare(io_uring_request_t *request) {
    const struct io_uring_sqe *entry = &request->entry;
    uint32_t update = IORING_POLL_UPDATE_EVENTS | IORING_POLL_UPDATE_USER_DATA;
    return entry->buf_index || entry->file_index || (entry->len & ~update) ? -EINVAL : 0;
}

/* Removes the poll request with user_data addr, or changes its events and user_data and polls it again. */
static int64_t poll_remove_issue(io_uring_request_t *request) {
    const struct io_uring_sqe *entry = &request->entry;
    io_uring_request_t *target = io_uring_cancelable_find(request->ring, entry->addr, IORING_OP_POLL_ADD);
    if (!target) return -ENOENT;
    if (!entry->len) { io_uring_request_complete(target, -ECANCELED); return 0; }
    if (entry->len & IORING_POLL_UPDATE_EVENTS) target->poll_events = entry->poll32_events & POLL_EVENTS_MASK;
    if (entry->len & IORING_POLL_UPDATE_USER_DATA) {
        io_uring_cancelable_remove(target);
        target->entry.user_data = entry->off;
        io_uring_request_set_cancelable(target);
    }
    io_uring_request_ready(target);
    return 0;
}

/* ── Timeouts ────────────────────────────────────────────────────────── */

/* Interrupt context: the services thread wakes the request's queue, whose hook puts it on the ready list. */
static void timer_expire(timer_event_t *timer) {
    io_uring_request_t *request = (io_uring_request_t *)((char *)timer - offsetof(io_uring_request_t, timer));
    linux_wait_queue_wake_deferred(&request->timer_queue, POLLIN);
}

static int timer_clock(uint32_t flags) {
    if (flags & IORING_TIMEOUT_BOOTTIME) return CLOCK_BOOTTIME;
    return (flags & IORING_TIMEOUT_REALTIME) ? CLOCK_REALTIME : CLOCK_MONOTONIC;
}

/* The timespec was copied at prepare; the request is woken at the deadline. */
static int64_t timer_start(io_uring_request_t *request) {
    uint32_t flags = request->entry.timeout_flags;
    uint64_t deadline_tick = linux_deadline_from_timespec(&request->timeout_value, timer_clock(flags), (flags & IORING_TIMEOUT_ABS) != 0);
    request->poll_events = POLLIN;
    int error = io_uring_hook_add(request, &request->timer_queue);
    if (error) return error;
    timer_event_initialize(&request->timer, timer_expire);
    request->timer_armed = 1;
    timer_event_arm(&request->timer, deadline_tick * SYSTEM_TIMER_NANOSECONDS_PER_TICK);
    return REQUEST_ARMED;
}

static int timespec_prepare(io_uring_request_t *request) {
    if (copy_from_user(&request->timeout_value, request->entry.addr, sizeof(struct timespec)) < 0) return -EFAULT;
    return linux_timespec_valid(&request->timeout_value) ? 0 : -EINVAL;
}

static int timeout_prepare(io_uring_request_t *request) {
    const struct io_uring_sqe *entry = &request->entry;
    uint32_t flags = entry->timeout_flags;
    if (entry->buf_index || entry->len != 1 || entry->file_index || (flags & ~SUPPORTED_TIMEOUT_FLAGS)) return -EINVAL;
    if ((flags & IORING_TIMEOUT_BOOTTIME) && (flags & IORING_TIMEOUT_REALTIME)) return -EINVAL;
    return timespec_prepare(request);
}

/* Completes with -ETIME at the deadline, or with 0 once sqe->off other completions were posted (Linux io_timeout). */
static int64_t timeout_issue(io_uring_request_t *request) {
    int64_t result = timer_start(request);
    if (result != REQUEST_ARMED || !request->entry.off) return result;
    request->completion_target = request->ring->counted_completions + request->entry.off;
    request->in_timeout_tree = 1;
    balanced_tree_insert(&request->ring->counted_timeouts, &request->timeout_node);
    return REQUEST_ARMED;
}

static int64_t timeout_retry(io_uring_request_t *request) { (void)request; return -ETIME; }

static int link_timeout_prepare(io_uring_request_t *request) {
    const struct io_uring_sqe *entry = &request->entry;
    if (entry->off || entry->buf_index || entry->len != 1 || entry->file_index || (entry->timeout_flags & ~LINK_TIMEOUT_FLAGS)) return -EINVAL;
    if ((entry->timeout_flags & IORING_TIMEOUT_BOOTTIME) && (entry->timeout_flags & IORING_TIMEOUT_REALTIME)) return -EINVAL;
    return timespec_prepare(request);
}

/* The guarded request is canceled at the deadline; the link timeout itself completes with -ETIME. */
static int64_t link_timeout_retry(io_uring_request_t *request) {
    io_uring_request_t *target = request->link_target;
    if (target) {
        request->link_target = NULL;
        target->link_timeout = NULL;
        io_uring_request_complete(target, -ECANCELED);
    }
    return -ETIME;
}

/* ── The table ───────────────────────────────────────────────────────── */

const io_uring_operation_t io_uring_operations[OPERATION_COUNT] = {
    [IORING_OP_NOP]            = { .prepare = nop_prepare, .issue = nop_issue },
    [IORING_OP_READV]          = { .needs_file = 1, .poll_events = POLLIN, .prepare = read_write_prepare,
                                   .attempt = vector_attempt, .issue = transfer_issue, .retry = transfer_run },
    [IORING_OP_WRITEV]         = { .needs_file = 1, .poll_events = POLLOUT, .prepare = read_write_prepare,
                                   .attempt = vector_attempt, .issue = transfer_issue, .retry = transfer_run },
    [IORING_OP_FSYNC]          = { .needs_file = 1, .prepare = fsync_prepare, .issue = fsync_issue },
    [IORING_OP_READ_FIXED]     = { .needs_file = 1, .poll_events = POLLIN, .prepare = read_write_prepare,
                                   .attempt = read_fixed_attempt, .issue = transfer_issue, .retry = transfer_run },
    [IORING_OP_WRITE_FIXED]    = { .needs_file = 1, .poll_events = POLLOUT, .prepare = read_write_prepare,
                                   .attempt = write_fixed_attempt, .issue = transfer_issue, .retry = transfer_run },
    [IORING_OP_POLL_ADD]       = { .needs_file = 1, .prepare = poll_add_prepare, .issue = poll_add_issue, .retry = poll_add_retry },
    [IORING_OP_POLL_REMOVE]    = { .prepare = poll_remove_prepare, .issue = poll_remove_issue },
    [IORING_OP_TIMEOUT]        = { .prepare = timeout_prepare, .issue = timeout_issue, .retry = timeout_retry },
    [IORING_OP_ACCEPT]         = { .needs_file = 1, .uses_ioprio = 1, .poll_events = POLLIN, .prepare = accept_prepare,
                                   .attempt = accept_attempt, .issue = transfer_issue, .retry = transfer_run },
    [IORING_OP_ASYNC_CANCEL]   = { .prepare = cancel_prepare, .issue = cancel_issue },
    [IORING_OP_LINK_TIMEOUT]   = { .prepare = link_timeout_prepare, .issue = timer_start, .retry = link_timeout_retry },
    [IORING_OP_CONNECT]        = { .needs_file = 1, .poll_events = POLLOUT, .prepare = connect_prepare,
                                   .attempt = connect_attempt, .issue = transfer_issue, .retry = transfer_run },
    [IORING_OP_CLOSE]          = { .prepare = close_prepare, .issue = close_issue },
    [IORING_OP_READ]           = { .needs_file = 1, .buffer_select = 1, .poll_events = POLLIN, .prepare = read_write_prepare,
                                   .attempt = read_attempt, .issue = transfer_issue, .retry = transfer_run },
    [IORING_OP_WRITE]          = { .needs_file = 1, .poll_events = POLLOUT, .prepare = read_write_prepare,
                                   .attempt = write_attempt, .issue = transfer_issue, .retry = transfer_run },
    [IORING_OP_SEND]           = { .needs_file = 1, .uses_ioprio = 1, .poll_events = POLLOUT, .prepare = send_receive_prepare,
                                   .attempt = send_attempt, .issue = transfer_issue, .retry = transfer_run },
    [IORING_OP_RECV]           = { .needs_file = 1, .uses_ioprio = 1, .buffer_select = 1, .poll_events = POLLIN,
                                   .prepare = send_receive_prepare, .attempt = receive_attempt,
                                   .issue = transfer_issue, .retry = transfer_run },
    [IORING_OP_PROVIDE_BUFFERS] = { .issue = provide_buffers_issue },
    [IORING_OP_REMOVE_BUFFERS]  = { .issue = remove_buffers_issue },
};
