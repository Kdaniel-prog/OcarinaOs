/* kernel/sched/utilization.h — per-CPU utilization as a PELT-style geometric average, the input of the frequency governor (see docs/kernel/scheduler.md). */
#pragma once
#include <stdint.h>

#define UTILIZATION_SCALE 1024   /* Linux SCHED_CAPACITY_SCALE: a CPU busy all the time */

typedef struct {
    uint64_t last_update;     // monotonic nanoseconds
    uint64_t period_busy;     // busy nanoseconds in the unfinished period
    uint64_t period_elapsed;  // nanoseconds of the unfinished period
    uint32_t average;         // 0..UTILIZATION_SCALE, halves every 32 idle periods (about 32 ms)
} utilization_t;

/* Accounts [last_update, now] as busy or idle; call it whenever the CPU changes between the two. */
void     utilization_update(utilization_t *utilization, uint64_t now, int busy);
