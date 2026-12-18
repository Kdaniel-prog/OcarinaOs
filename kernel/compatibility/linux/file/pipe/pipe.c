#include "pipe.h"
#include "compatibility/linux/process/task.h"
#include "lib/locks/sleep_lock.h"
#include "sched/kernel_lock.h"
#include "mm/heap/heap.h"
#include <stddef.h>

/* mutex guards the ring; count, readers and writers are also read without it by poll (docs/kernel/linux-abi.md, "Pipes"). */
typedef struct pipe {
    sleep_lock_t mutex;
    uint8_t  *buffer;
    uint64_t  head;        /* index of the oldest byte */
    uint64_t  count;       /* bytes stored */
    int       readers;
    int       writers;
    int       ends;                     /* open ends; the release that drops the last frees the pipe */
    linux_wait_queue_t readers_queue;   /* data arrived or the last writer left */
    linux_wait_queue_t writers_queue;   /* room freed or the last reader left */
} pipe_t;

static uint64_t pipe_count(pipe_t *pipe) { return __atomic_load_n(&pipe->count, __ATOMIC_ACQUIRE); }
static int pipe_readers(pipe_t *pipe) { return __atomic_load_n(&pipe->readers, __ATOMIC_ACQUIRE); }
static int pipe_writers(pipe_t *pipe) { return __atomic_load_n(&pipe->writers, __ATOMIC_ACQUIRE); }

static int pipe_read_poll(open_file_t *file, poll_table_t *table) {
    pipe_t *pipe = file->private_data;
    poll_wait(table, &pipe->readers_queue);
    int ready = 0;
    if (pipe_count(pipe)) ready |= POLLIN;
    if (!pipe_writers(pipe)) ready |= POLLHUP;
    return ready;
}

static int pipe_write_poll(open_file_t *file, poll_table_t *table) {
    pipe_t *pipe = file->private_data;
    poll_wait(table, &pipe->writers_queue);
    if (!pipe_readers(pipe)) return POLLERR;
    return PIPE_CAPACITY - pipe_count(pipe) >= PIPE_BUF ? POLLOUT : 0;   /* room for an atomic write, as on Linux */
}

/* Copies out of the ring in at most two pieces; called with the mutex held. */
static uint64_t ring_take(pipe_t *pipe, uint8_t *destination, uint64_t count) {
    uint64_t taken = count < pipe->count ? count : pipe->count;
    uint64_t first = PIPE_CAPACITY - pipe->head < taken ? PIPE_CAPACITY - pipe->head : taken;
    memory_copy(destination, pipe->buffer + pipe->head, first);
    memory_copy(destination + first, pipe->buffer, taken - first);
    pipe->head = (pipe->head + taken) % PIPE_CAPACITY;
    __atomic_store_n(&pipe->count, pipe->count - taken, __ATOMIC_RELEASE);
    return taken;
}

/* Copies into the ring; a write of at most PIPE_BUF bytes goes in whole or not at all (POSIX atomicity). */
static uint64_t ring_put(pipe_t *pipe, const uint8_t *source, uint64_t count) {
    uint64_t room = PIPE_CAPACITY - pipe->count;
    if (count <= PIPE_BUF && room < count) return 0;
    uint64_t put = count < room ? count : room;
    uint64_t tail = (pipe->head + pipe->count) % PIPE_CAPACITY;
    uint64_t first = PIPE_CAPACITY - tail < put ? PIPE_CAPACITY - tail : put;
    memory_copy(pipe->buffer + tail, source, first);
    memory_copy(pipe->buffer, source + first, put - first);
    __atomic_store_n(&pipe->count, pipe->count + put, __ATOMIC_RELEASE);
    return put;
}

static int64_t pipe_read(open_file_t *file, void *buffer, uint64_t count) {
    pipe_t *pipe = file->private_data;
    if (!count) return 0;
    for (;;) {
        int result = file_wait_ready(file, POLLIN);
        if (result < 0) return result;
        sleep_lock_acquire(&pipe->mutex);
        uint64_t done = ring_take(pipe, buffer, count);
        sleep_lock_release(&pipe->mutex);
        if (done) {
            linux_wait_queue_wake(&pipe->writers_queue, POLLOUT);
            return (int64_t)done;
        }
        if (!pipe_writers(pipe)) return 0;   /* another reader emptied it, or end of file */
    }
}

static void pipe_broken(void) {
    signal_information_t information = { .code = SI_USER, .sender_pid = linux_pid(linux_current_process()) };
    kernel_lock_acquire();
    signal_send_thread(linux_current_thread(), SIGPIPE, &information);
    kernel_lock_release();
}

static int64_t pipe_write(open_file_t *file, const void *buffer, uint64_t count) {
    pipe_t *pipe = file->private_data;
    const uint8_t *source = buffer;
    uint64_t done = 0;
    while (done < count) {
        if (!pipe_readers(pipe)) {
            pipe_broken();
            return done ? (int64_t)done : -EPIPE;
        }
        int result = file_wait_ready(file, POLLOUT);
        if (result < 0) return done ? (int64_t)done : result;
        sleep_lock_acquire(&pipe->mutex);
        uint64_t written = pipe_readers(pipe) ? ring_put(pipe, source + done, count - done) : 0;
        sleep_lock_release(&pipe->mutex);
        done += written;
        if (written) linux_wait_queue_wake(&pipe->readers_queue, POLLIN);
    }
    return (int64_t)done;
}

static int64_t pipe_ioctl(open_file_t *file, uint64_t request, uint64_t argument) {
    pipe_t *pipe = file->private_data;
    if (request != FIONREAD) return -ENOTTY;
    return put_user((int32_t)pipe_count(pipe), argument);
}

/* Releases run under the kernel lock (open_file_release), so the two ends never free the pipe twice. */
/* The two ends' releases may run at once on two CPUs; only the second one frees. */
static void pipe_free_if_unused(pipe_t *pipe) {
    if (__atomic_sub_fetch(&pipe->ends, 1, __ATOMIC_ACQ_REL)) return;
    linux_wait_queue_destroy(&pipe->readers_queue);
    linux_wait_queue_destroy(&pipe->writers_queue);
    kfree(pipe->buffer);
    kfree(pipe);
}

static void pipe_read_release(open_file_t *file) {
    pipe_t *pipe = file->private_data;
    if (!__atomic_sub_fetch(&pipe->readers, 1, __ATOMIC_ACQ_REL)) linux_wait_queue_wake(&pipe->writers_queue, POLLERR);
    pipe_free_if_unused(pipe);
}

static void pipe_write_release(open_file_t *file) {
    pipe_t *pipe = file->private_data;
    if (!__atomic_sub_fetch(&pipe->writers, 1, __ATOMIC_ACQ_REL)) linux_wait_queue_wake(&pipe->readers_queue, POLLHUP);
    pipe_free_if_unused(pipe);
}

static const file_operations_t pipe_read_operations = {
    .read = pipe_read, .poll = pipe_read_poll, .ioctl = pipe_ioctl, .release = pipe_read_release, .lock_free = 1, .release_lock_free = 1,
};
static const file_operations_t pipe_write_operations = {
    .write = pipe_write, .poll = pipe_write_poll, .ioctl = pipe_ioctl, .release = pipe_write_release, .lock_free = 1, .release_lock_free = 1,
};

int pipe_create(open_file_t **read_end, open_file_t **write_end) {
    pipe_t *pipe = kmalloc(sizeof(pipe_t));
    uint8_t *buffer = kmalloc(PIPE_CAPACITY);
    open_file_t *reader = open_file_create(&pipe_read_operations, O_RDONLY, VFS_TYPE_FIFO);
    open_file_t *writer = open_file_create(&pipe_write_operations, O_WRONLY, VFS_TYPE_FIFO);
    if (!pipe || !buffer || !reader || !writer) {
        kfree(pipe); kfree(buffer); kfree(reader); kfree(writer);
        return -ENOMEM;
    }
    *pipe = (pipe_t){ .mutex = SLEEP_LOCK_INITIALIZER, .buffer = buffer, .readers = 1, .writers = 1, .ends = 2 };
    reader->private_data = pipe;
    writer->private_data = pipe;
    *read_end  = reader;
    *write_end = writer;
    return 0;
}
