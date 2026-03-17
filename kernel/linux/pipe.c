/*
 * kernel/linux/pipe.c — anonymous kernel pipe pool
 */
#include "pipe.h"
#include "platform/serial.h"
#include <stddef.h>

static pipe_t g_pool[PIPE_MAX];

pipe_t *pipe_alloc(void) {
    for (int i = 0; i < PIPE_MAX; i++) {
        if (!g_pool[i].in_use) {
            pipe_t *p = &g_pool[i];
            /* zero-init */
            uint8_t *b = (uint8_t *)p;
            for (int j = 0; j < (int)sizeof(pipe_t); j++) b[j] = 0;
            p->in_use = 1;
            return p;
        }
    }
    serial_puts("[PIPE] pool exhausted\n");
    return (void*)0;
}

void pipe_close_write(pipe_t *p) {
    if (!p) return;
    p->wr_closed = 1;
    if (p->rd_closed) p->in_use = 0;
}

void pipe_close_read(pipe_t *p) {
    if (!p) return;
    p->rd_closed = 1;
    if (p->wr_closed) p->in_use = 0;
}
