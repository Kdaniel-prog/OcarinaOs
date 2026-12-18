/* Exercise the real block wait loop with a delayed timer interrupt and no device interrupt. */
#include "block/block.h"
#include "hal/platform/time/system_timer.h"

volatile uint64_t tick_count;
static uint64_t now;
static uint64_t ready_at;
static unsigned waits;

uint64_t system_timer_nanoseconds(void) {
    return now * SYSTEM_TIMER_NANOSECONDS_PER_TICK;
}

int wait_queue_wait_timeout(wait_queue_t *queue, int (*condition)(void *), void *context, uint64_t deadline) {
    (void)queue;
    if (++waits > 1000 || deadline <= now) {
        tick_count = now;
        return 0;
    }
    now = deadline;
    tick_count = now;
    return condition(context);
}

static int finished(void *context) {
    (void)context;
    return now >= ready_at;
}

int main(void) {
    now = 10 * SYSTEM_TIMER_TICKS_PER_SECOND;
    tick_count = 0;
    ready_at = now + 2;
    if (!block_command_wait(0, finished, 0, 0) || now > ready_at + SYSTEM_TIMER_TICKS_PER_SECOND / 10) return 1;
    ready_at = now + 1;
    if (!block_command_wait(0, finished, 0, 1) || now != ready_at) return 2;
    ready_at = UINT64_MAX;
    uint64_t start = now;
    if (block_command_wait(0, finished, 0, 0) || now != start + BLOCK_COMMAND_TIMEOUT_TICKS) return 3;
    return 0;
}
