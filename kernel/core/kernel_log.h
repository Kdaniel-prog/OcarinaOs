/* kernel/core/kernel_log.h — ring of the latest console output, read back newest first for pstore (see docs/crash-capture.md). */
#pragma once
#include <stdint.h>

#define KERNEL_LOG_BYTES 16384   /* holds Linux's default kmsg_bytes (10 KiB) of pstore dump */

/* Position before the oldest text a backward read has not returned yet. */
typedef struct {
    uint64_t end;
} kernel_log_iterator_t;

/* Lock-free append of one console character; carriage returns are dropped. */
void kernel_log_append(char character);
void kernel_log_rewind(kernel_log_iterator_t *iterator);
/* Copies the newest whole lines before the iterator that fit in capacity, oldest first; returns their length, 0 when done. */
uint64_t kernel_log_read_backward(kernel_log_iterator_t *iterator, char *buffer, uint64_t capacity);
