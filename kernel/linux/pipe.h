/*
 * kernel/linux/pipe.h — anonymous kernel pipe (used by sys_pipe)
 *
 * Each pipe_t is a one-way FIFO with a 4 KB ring buffer.
 * Two fd_entry_t records reference the same pipe_t:
 *   read  end: fd_entry_t.pipe_write = 0
 *   write end: fd_entry_t.pipe_write = 1
 */
#pragma once
#include <stdint.h>

#define PIPE_BUF  4096
#define PIPE_MAX  16

typedef struct pipe_obj {
    uint8_t           buf[PIPE_BUF];
    volatile uint32_t head, tail;
    volatile int      wr_closed;   /* write end has been closed */
    volatile int      rd_closed;   /* read  end has been closed */
    int               in_use;
} pipe_t;

/* Allocate / release from static pool */
pipe_t *pipe_alloc(void);
void    pipe_close_write(pipe_t *p);
void    pipe_close_read (pipe_t *p);

/* Inline ring-buffer accessors */
static inline int pipe_push(pipe_t *p, const uint8_t *data, uint32_t len) {
    uint32_t written = 0;
    while (written < len) {
        uint32_t next = (p->tail + 1) % PIPE_BUF;
        if (next == p->head) break;   /* full */
        p->buf[p->tail] = data[written++];
        p->tail = next;
    }
    return (int)written;
}

static inline int pipe_pop(pipe_t *p, uint8_t *buf, uint32_t len) {
    uint32_t nread = 0;
    while (nread < len && p->head != p->tail) {
        buf[nread++] = p->buf[p->head];
        p->head = (p->head + 1) % PIPE_BUF;
    }
    return (int)nread;
}

static inline int pipe_readable(pipe_t *p) {
    return p->head != p->tail;
}
