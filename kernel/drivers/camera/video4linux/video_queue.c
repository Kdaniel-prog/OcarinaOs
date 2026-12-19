/* kernel/drivers/camera/video4linux/video_queue.c — V4L2 capture buffer queue like Linux videobuf2 (see docs/drivers/camera.md). */
#include "video_queue.h"
#include "lib/memory.h"
#include "mm/heap/heap.h"
#include "mm/physical/pmm.h"
#include "mm/virtual/vmm.h"
#include "compatibility/linux/file/fd.h"
#include "hal/platform/time/system_timer.h"

#define VIDEO_PAGE_SIZE        4096u
#define NANOSECONDS_PER_SECOND 1000000000ull
#define NANOSECONDS_PER_MICROSECOND 1000ull
#define BUFFER_FLAGS_ALWAYS    (V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC | V4L2_BUF_FLAG_TSTAMP_SRC_SOE)
#define EXPORT_FLAGS_ALLOWED   (O_ACCMODE | O_CLOEXEC)
#define FRAME_READY_EVENTS     (POLLIN | POLLRDNORM)

static uint64_t page_up(uint64_t bytes) { return (bytes + VIDEO_PAGE_SIZE - 1) & ~(uint64_t)(VIDEO_PAGE_SIZE - 1); }

/* ── Buffer nodes ──────────────────────────────────────────────────────── */

static void buffer_release(vnode_t *vnode) {
    if (!vnode_release_finish(vnode)) return;
    video_buffer_t *buffer = vnode->private;
    page_runs_free(&buffer->memory);
    kfree(buffer);
}

/* Page behind page_index with a reference for the mapping, which drops it at unmap. */
static uint64_t buffer_page(vnode_t *vnode, uint64_t page_index) {
    video_buffer_t *buffer = vnode->private;
    const page_run_t *run = page_index < vnode->size / VIDEO_PAGE_SIZE ? page_runs_find(&buffer->memory, page_index) : NULL;
    uint64_t physical = run ? run->physical_address + (page_index - run->first_page) * VIDEO_PAGE_SIZE : 0;
    return physical && pmm_page_reference(physical) ? physical : 0;
}

static vnode_ops_t buffer_operations = { .release = buffer_release, .page = buffer_page };

/* Zeroed: the pages are mapped into the application before any frame lands in them. */
static video_buffer_t *buffer_allocate(uint32_t index, uint32_t capacity) {
    video_buffer_t *buffer = kmalloc(sizeof(video_buffer_t));
    if (!buffer) return NULL;
    memory_zero(buffer, sizeof(*buffer));
    uint64_t bytes = page_up(capacity);
    if (!page_runs_allocate(&buffer->memory, bytes / VIDEO_PAGE_SIZE, MEMORY_TAG)) {
        kfree(buffer);
        return NULL;
    }
    for (uint32_t run_index = 0; run_index < buffer->memory.run_count; run_index++) {
        const page_run_t *run = page_runs_entry(&buffer->memory, run_index);
        memory_zero(phys_to_virt(run->physical_address), run->page_count * VIDEO_PAGE_SIZE);
    }
    buffer->index = index;
    buffer->capacity = capacity;
    buffer->node.type = VFS_TYPE_CHR;
    buffer->node.ops = &buffer_operations;
    buffer->node.private = buffer;
    buffer->node.size = bytes;
    vnode_retain(&buffer->node);
    return buffer;
}

static uint64_t buffer_offset(const video_buffer_t *buffer) { return buffer->index * buffer->node.size; }

/* ── Lists ─────────────────────────────────────────────────────────────── */

static void list_append(video_buffer_list_t *list, video_buffer_t *buffer) {
    buffer->next = NULL;
    if (list->last) list->last->next = buffer;
    else list->first = buffer;
    list->last = buffer;
}

static video_buffer_t *list_take(video_buffer_list_t *list) {
    video_buffer_t *buffer = list->first;
    if (!buffer) return NULL;
    list->first = buffer->next;
    if (!list->first) list->last = NULL;
    return buffer;
}

/* ── Queue ioctls ──────────────────────────────────────────────────────── */

int video_queue_stream_on(video_queue_t *queue) {
    if (queue->count == 0) return -EINVAL;
    uint64_t flags = spinlock_acquire_save(&queue->lock);
    queue->streaming = 1;
    queue->error = 0;
    queue->sequence = 0;
    spinlock_release_restore(&queue->lock, flags);
    return 0;
}

void video_queue_stream_off(video_queue_t *queue, uint8_t error) {
    uint64_t flags = spinlock_acquire_save(&queue->lock);
    queue->streaming = 0;
    queue->error = error;
    queue->queued = (video_buffer_list_t){ NULL, NULL };
    queue->done = (video_buffer_list_t){ NULL, NULL };
    for (uint32_t index = 0; index < queue->count; index++) queue->buffers[index]->state = VIDEO_BUFFER_DEQUEUED;
    spinlock_release_restore(&queue->lock, flags);
    linux_wait_queue_wake_all(&queue->done_queue);
}

void video_queue_free(video_queue_t *queue) {
    video_queue_stream_off(queue, queue->error);
    video_buffer_t *released[VIDEO_QUEUE_MAXIMUM_BUFFERS];
    uint64_t flags = spinlock_acquire_save(&queue->lock);   /* unpublished first: mmap looks buffers up without the device lock */
    uint32_t count = queue->count;
    memory_copy(released, queue->buffers, count * sizeof(released[0]));
    memory_zero(queue->buffers, sizeof(queue->buffers));
    queue->count = 0;
    spinlock_release_restore(&queue->lock, flags);
    for (uint32_t index = 0; index < count; index++) vnode_release(&released[index]->node);
    queue->owner = NULL;
}

/* Like Linux vb2_core_reqbufs: count 0 frees, a smaller grant than asked is fine, none at all is ENOMEM. */
int video_queue_request(video_queue_t *queue, struct v4l2_requestbuffers *request, uint32_t buffer_bytes) {
    if (request->type != V4L2_BUF_TYPE_VIDEO_CAPTURE || request->memory != V4L2_MEMORY_MMAP) return -EINVAL;
    if (queue->streaming) return -EBUSY;
    request->capabilities = V4L2_BUF_CAP_SUPPORTS_MMAP | V4L2_BUF_CAP_SUPPORTS_ORPHANED_BUFS;
    request->flags = 0;
    memory_zero(request->reserved, sizeof(request->reserved));
    video_queue_free(queue);
    if (request->count == 0) return 0;
    if (buffer_bytes == 0 || buffer_bytes > VIDEO_QUEUE_MAXIMUM_BUFFER_BYTES) return -EINVAL;
    uint32_t wanted = request->count < VIDEO_QUEUE_MAXIMUM_BUFFERS ? request->count : VIDEO_QUEUE_MAXIMUM_BUFFERS;
    video_buffer_t *allocated[VIDEO_QUEUE_MAXIMUM_BUFFERS];
    uint32_t count = 0;
    while (count < wanted && (allocated[count] = buffer_allocate(count, buffer_bytes))) count++;
    if (count == 0) return -ENOMEM;
    uint64_t flags = spinlock_acquire_save(&queue->lock);
    memory_copy(queue->buffers, allocated, count * sizeof(allocated[0]));
    queue->count = count;
    spinlock_release_restore(&queue->lock, flags);
    request->count = count;
    return 0;
}

static uint32_t buffer_flags(const video_buffer_t *buffer) {
    uint32_t flags = BUFFER_FLAGS_ALWAYS;
    if (__atomic_load_n(&buffer->node.reference_count, __ATOMIC_RELAXED) > 1) flags |= V4L2_BUF_FLAG_MAPPED;   /* mapped or exported */
    if (buffer->state == VIDEO_BUFFER_QUEUED || buffer->state == VIDEO_BUFFER_ACTIVE) flags |= V4L2_BUF_FLAG_QUEUED;
    if (buffer->state == VIDEO_BUFFER_DONE) flags |= V4L2_BUF_FLAG_DONE;
    if (buffer->state == VIDEO_BUFFER_DONE && buffer->error) flags |= V4L2_BUF_FLAG_ERROR;
    return flags;
}

/* Under the queue lock. */
static void buffer_describe(const video_buffer_t *buffer, struct v4l2_buffer *out) {
    memory_zero(out, sizeof(*out));
    out->index = buffer->index;
    out->type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    out->bytesused = buffer->state == VIDEO_BUFFER_DONE || buffer->state == VIDEO_BUFFER_DEQUEUED ? buffer->bytes_used : 0;
    out->flags = buffer_flags(buffer);
    out->field = V4L2_FIELD_NONE;
    out->timestamp.tv_sec = (int64_t)(buffer->timestamp / NANOSECONDS_PER_SECOND);
    out->timestamp.tv_usec = (int64_t)(buffer->timestamp % NANOSECONDS_PER_SECOND / NANOSECONDS_PER_MICROSECOND);
    out->sequence = buffer->sequence;
    out->memory = V4L2_MEMORY_MMAP;
    out->m.offset = (uint32_t)buffer_offset(buffer);
    out->length = buffer->capacity;
}

static video_buffer_t *buffer_lookup(const video_queue_t *queue, uint32_t type, uint32_t index) {
    if (type != V4L2_BUF_TYPE_VIDEO_CAPTURE || index >= queue->count) return NULL;
    return queue->buffers[index];
}

int video_queue_query(video_queue_t *queue, struct v4l2_buffer *buffer) {
    const video_buffer_t *found = buffer_lookup(queue, buffer->type, buffer->index);
    if (!found) return -EINVAL;
    uint64_t flags = spinlock_acquire_save(&queue->lock);
    buffer_describe(found, buffer);
    spinlock_release_restore(&queue->lock, flags);
    return 0;
}

int video_queue_enqueue(video_queue_t *queue, struct v4l2_buffer *buffer) {
    video_buffer_t *found = buffer_lookup(queue, buffer->type, buffer->index);
    if (!found || buffer->memory != V4L2_MEMORY_MMAP) return -EINVAL;
    uint64_t flags = spinlock_acquire_save(&queue->lock);
    int result = queue->error ? -EIO : (found->state != VIDEO_BUFFER_DEQUEUED ? -EINVAL : 0);
    if (result == 0) {
        found->state = VIDEO_BUFFER_QUEUED;
        found->bytes_used = 0;
        found->error = 0;
        list_append(&queue->queued, found);
        buffer_describe(found, buffer);
    }
    spinlock_release_restore(&queue->lock, flags);
    return result;
}

static int dequeue_ready(void *context) {
    video_queue_t *queue = context;
    uint64_t flags = spinlock_acquire_save(&queue->lock);
    int ready = queue->done.first || !queue->streaming || queue->error;
    spinlock_release_restore(&queue->lock, flags);
    return ready;
}

/* Under the queue lock: 0 with a done buffer taken, else what DQBUF returns now. */
static int dequeue_take(video_queue_t *queue, struct v4l2_buffer *buffer) {
    if (!queue->streaming) return -EINVAL;
    if (queue->error) return -EIO;
    video_buffer_t *done = list_take(&queue->done);
    if (!done) return -EAGAIN;
    buffer_describe(done, buffer);
    done->state = VIDEO_BUFFER_DEQUEUED;
    buffer->flags &= ~V4L2_BUF_FLAG_DONE;
    return 0;
}

/* Linux vb2_core_dqbuf: an unplugged queue is EIO, a stopped one EINVAL, an empty non-blocking one EAGAIN. */
int video_queue_dequeue(video_queue_t *queue, struct v4l2_buffer *buffer, int nonblocking, sleep_lock_t *lock) {
    if (buffer->type != V4L2_BUF_TYPE_VIDEO_CAPTURE || buffer->memory != V4L2_MEMORY_MMAP) return -EINVAL;
    for (;;) {
        uint64_t flags = spinlock_acquire_save(&queue->lock);
        int result = dequeue_take(queue, buffer);
        spinlock_release_restore(&queue->lock, flags);
        if (result != -EAGAIN || nonblocking) return result;
        sleep_lock_release(lock);
        int woken = linux_wait_queue_sleep_unless(&queue->done_queue, 0, dequeue_ready, queue);
        sleep_lock_acquire(lock);
        if (woken == WAIT_INTERRUPTED) return -EINTR;
    }
}

/* Like Linux vb2_core_expbuf: a dma-buf fd on the buffer's node, which keeps the memory after REQBUFS 0. */
int video_queue_export(video_queue_t *queue, struct v4l2_exportbuffer *export) {
    video_buffer_t *found = buffer_lookup(queue, export->type, export->index);
    if (!found || export->plane != 0 || (export->flags & ~(uint32_t)EXPORT_FLAGS_ALLOWED)) return -EINVAL;
    fd_table_t *table = fd_table_current();
    if (!table) return -EBADF;
    open_file_t *file;
    int result = open_file_from_vnode(&found->node, "/dmabuf:", export->flags & O_ACCMODE, &file);
    if (result < 0) return result;
    int descriptor = fd_install(table, file, 0, (export->flags & O_CLOEXEC) != 0);
    if (descriptor < 0) return descriptor;
    export->fd = descriptor;
    return 0;
}

/* Linux vb2_core_poll: nothing to wait for while stopped or unplugged. */
int video_queue_poll(video_queue_t *queue, poll_table_t *table) {
    poll_wait(table, &queue->done_queue);
    uint64_t flags = spinlock_acquire_save(&queue->lock);
    int events = !queue->streaming || queue->error ? POLLERR : (queue->done.first ? FRAME_READY_EVENTS : 0);
    spinlock_release_restore(&queue->lock, flags);
    return events;
}

/* Like Linux vb2_mmap: the offset must be a buffer's start as QUERYBUF reported it. */
vnode_t *video_queue_map(video_queue_t *queue, uint64_t *offset, int *error) {
    *error = -EINVAL;
    vnode_t *node = NULL;
    uint64_t flags = spinlock_acquire_save(&queue->lock);
    uint64_t stride = queue->count ? queue->buffers[0]->node.size : 0;
    if (stride && *offset % stride == 0 && *offset / stride < queue->count) {
        node = &queue->buffers[*offset / stride]->node;
        vnode_retain(node);
        *offset = 0;
    }
    spinlock_release_restore(&queue->lock, flags);
    return node;
}

/* ── Driver side ───────────────────────────────────────────────────────── */

video_buffer_t *video_queue_frame_begin(video_queue_t *queue) {
    uint64_t flags = spinlock_acquire_save(&queue->lock);
    video_buffer_t *buffer = NULL;
    if (queue->streaming && !queue->error) {
        queue->sequence++;
        buffer = list_take(&queue->queued);
    }
    if (buffer) {
        buffer->state = VIDEO_BUFFER_ACTIVE;
        buffer->sequence = queue->sequence - 1;
        buffer->timestamp = system_timer_nanoseconds();
    }
    spinlock_release_restore(&queue->lock, flags);
    return buffer;
}

void video_queue_buffer_done(video_queue_t *queue, video_buffer_t *buffer) {
    uint64_t flags = spinlock_acquire_save(&queue->lock);
    int active = buffer->state == VIDEO_BUFFER_ACTIVE;
    if (active) {
        buffer->state = VIDEO_BUFFER_DONE;
        list_append(&queue->done, buffer);
    }
    spinlock_release_restore(&queue->lock, flags);
    if (active) linux_wait_queue_wake(&queue->done_queue, FRAME_READY_EVENTS);
}

void video_queue_fail(video_queue_t *queue) {
    uint64_t flags = spinlock_acquire_save(&queue->lock);
    queue->error = 1;
    spinlock_release_restore(&queue->lock, flags);
    linux_wait_queue_wake_all(&queue->done_queue);
}

void video_buffer_append(video_buffer_t *buffer, const uint8_t *data, uint32_t length) {
    if (length > buffer->capacity - buffer->bytes_used) {
        length = buffer->capacity - buffer->bytes_used;
        buffer->error = 1;
    }
    while (length) {
        uint64_t page_index = buffer->bytes_used / VIDEO_PAGE_SIZE;
        const page_run_t *run = page_runs_find(&buffer->memory, page_index);
        uint64_t run_offset = buffer->bytes_used - run->first_page * VIDEO_PAGE_SIZE;
        uint64_t room = run->page_count * VIDEO_PAGE_SIZE - run_offset;
        uint32_t chunk = length < room ? length : (uint32_t)room;
        memory_copy((uint8_t *)phys_to_virt(run->physical_address) + run_offset, data, chunk);
        buffer->bytes_used += chunk;
        data += chunk;
        length -= chunk;
    }
}
