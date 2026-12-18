/* kernel/hal/cpu/poll.h — bounded polling and tick sleeping for driver waits that have no interrupt (see docs/drivers/storage.md). */
#pragma once
#include <stdint.h>
#include "hal/platform/time/system_timer.h"
#include "sched/sched.h"

static inline void poll_delay_microseconds(uint32_t microseconds) { system_timer_delay_microseconds(microseconds); }

/* Evaluates to nonzero once condition holds, or to zero after timeout_microseconds. */
#define POLL_UNTIL(condition, timeout_microseconds) ({                               \
    uint32_t poll_elapsed_microseconds = 0;                                          \
    while (!(condition) && poll_elapsed_microseconds++ < (uint32_t)(timeout_microseconds)) \
        system_timer_delay_microseconds(1);                                          \
    (condition); })

#define SLEEP_TICKS_FROM_MILLISECONDS(milliseconds) ((uint64_t)(milliseconds) * SYSTEM_TIMER_TICKS_PER_SECOND / 1000 + 1)

/* Like POLL_UNTIL for slow device state changes that raise no interrupt: sleeps one tick between checks instead of spinning. */
#define SLEEP_UNTIL(condition, timeout_milliseconds) ({                              \
    uint64_t sleep_deadline_tick = tick_count + SLEEP_TICKS_FROM_MILLISECONDS(timeout_milliseconds); \
    while (!(condition) && tick_count < sleep_deadline_tick) sched_sleep_until(tick_count + 1); \
    (condition); })
