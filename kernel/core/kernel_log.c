/* kernel/core/kernel_log.c — console output ring for the panic dump; like Linux kmsg_dump_get_buffer it hands out whole lines. */
#include "kernel_log.h"

static char     ring[KERNEL_LOG_BYTES];
static uint64_t written;   /* characters ever appended; ring holds the last KERNEL_LOG_BYTES of them */

void kernel_log_append(char character) {
    if (character == '\r') return;
    uint64_t position = __atomic_fetch_add(&written, 1, __ATOMIC_RELAXED);
    ring[position % KERNEL_LOG_BYTES] = character;
}

void kernel_log_rewind(kernel_log_iterator_t *iterator) {
    iterator->end = __atomic_load_n(&written, __ATOMIC_ACQUIRE);
}

static uint64_t oldest_position(void) {
    uint64_t total = __atomic_load_n(&written, __ATOMIC_ACQUIRE);
    return total > KERNEL_LOG_BYTES ? total - KERNEL_LOG_BYTES : 0;
}

uint64_t kernel_log_read_backward(kernel_log_iterator_t *iterator, char *buffer, uint64_t capacity) {
    uint64_t oldest = oldest_position();
    if (iterator->end <= oldest || capacity == 0) return 0;
    uint64_t start = iterator->end - oldest > capacity ? iterator->end - capacity : oldest;
    if (start > oldest) {
        uint64_t line_start = start;
        while (line_start < iterator->end && ring[(line_start - 1) % KERNEL_LOG_BYTES] != '\n') line_start++;
        if (line_start < iterator->end) start = line_start;   /* a line longer than capacity is cut instead */
    }
    uint64_t length = iterator->end - start;
    for (uint64_t index = 0; index < length; index++) buffer[index] = ring[(start + index) % KERNEL_LOG_BYTES];
    iterator->end = start;
    return length;
}
