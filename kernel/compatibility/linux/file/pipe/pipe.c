#include "pipe.h"
#include "compatibility/linux/process/task.h"
#include "mm/heap/heap.h"
#include <stddef.h>

typedef struct pipe {
    uint8_t  *buffer;
    uint64_t  head;        /* index of the oldest byte */
    uint64_t  count;       /* bytes stored */
    int       readers;
    int       writers;
    linux_wait_queue_t readers_queue;   /* data arrived or the last writer left */
    linux_wait_queue_t writers_queue;   /* room freed or the last reader left */
} pipe_t;

static int pipe_read_poll(open_file_t *file, poll_table_t *table) {
    pipe_t *pipe = file->private_data;
    poll_wait(table, &pipe->readers_queue);
    int ready = 0;
    if (pipe->count) ready |= POLLIN;
    if (!pipe->writers) ready |= POLLHUP;
    return ready;
}

static int pipe_write_poll(open_file_t *file, poll_table_t *table) {
    pipe_t *pipe = file->private_data;
    poll_wait(table, &pipe->writers_queue);
    if (!pipe->readers) return POLLERR;
    return PIPE_CAPACITY - pipe->count >= PIPE_BUF ? POLLOUT : 0;   /* room for an atomic write, as on Linux */
}

static int64_t pipe_read(open_file_t *file, void *buffer, uint64_t count) {
    pipe_t *pipe = file->private_data;
    if (!count) return 0;
    int result = file_wait_ready(file, POLLIN);
    if (result < 0) return result;
    uint64_t done = 0;
    uint8_t *destination = buffer;
    while (done < count && pipe->count) {
        destination[done++] = pipe->buffer[pipe->head];
        pipe->head = (pipe->head + 1) % PIPE_CAPACITY;
        pipe->count--;
    }
    if (done) linux_wait_queue_wake(&pipe->writers_queue, POLLOUT);
    return (int64_t)done;
}

static int64_t pipe_write(open_file_t *file, const void *buffer, uint64_t count) {
    pipe_t *pipe = file->private_data;
    const uint8_t *source = buffer;
    uint64_t done = 0;
    while (done < count) {
        if (!pipe->readers) {
            signal_information_t information = { .code = SI_USER, .sender_pid = linux_pid(linux_current_process()) };
            signal_send_thread(linux_current_thread(), SIGPIPE, &information);
            return done ? (int64_t)done : -EPIPE;
        }
        int result = file_wait_ready(file, POLLOUT);
        if (result < 0) return done ? (int64_t)done : result;
        if (!pipe->readers) continue;
        while (done < count && pipe->count < PIPE_CAPACITY) {
            pipe->buffer[(pipe->head + pipe->count) % PIPE_CAPACITY] = source[done++];
            pipe->count++;
        }
        linux_wait_queue_wake(&pipe->readers_queue, POLLIN);
    }
    return (int64_t)done;
}

static int64_t pipe_ioctl(open_file_t *file, uint64_t request, uint64_t argument) {
    pipe_t *pipe = file->private_data;
    if (request != FIONREAD) return -ENOTTY;
    return put_user((int32_t)pipe->count, argument);
}

static void pipe_free_if_unused(pipe_t *pipe) {
    if (pipe->readers || pipe->writers) return;
    kfree(pipe->buffer);
    kfree(pipe);
}

static void pipe_read_release(open_file_t *file) {
    pipe_t *pipe = file->private_data;
    if (!--pipe->readers) linux_wait_queue_wake(&pipe->writers_queue, POLLERR);
    pipe_free_if_unused(pipe);
}

static void pipe_write_release(open_file_t *file) {
    pipe_t *pipe = file->private_data;
    if (!--pipe->writers) linux_wait_queue_wake(&pipe->readers_queue, POLLHUP);
    pipe_free_if_unused(pipe);
}

static const file_operations_t pipe_read_operations = {
    .read = pipe_read, .poll = pipe_read_poll, .ioctl = pipe_ioctl, .release = pipe_read_release,
};
static const file_operations_t pipe_write_operations = {
    .write = pipe_write, .poll = pipe_write_poll, .ioctl = pipe_ioctl, .release = pipe_write_release,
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
    memory_set(pipe, 0, sizeof(pipe_t));
    pipe->buffer  = buffer;
    pipe->readers = 1;
    pipe->writers = 1;
    reader->private_data = pipe;
    writer->private_data = pipe;
    *read_end  = reader;
    *write_end = writer;
    return 0;
}
