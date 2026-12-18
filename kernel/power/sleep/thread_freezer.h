/* kernel/power/sleep/thread_freezer.h — freezable kernel threads: they park between jobs while devices sleep (see docs/drivers/sleep.md). */
#pragma once
#include "sched/sched.h"
#include <stdint.h>

/* At the thread's start: the freezer wakes work_queue so a waiting thread reaches its freezer point. */
void system_sleep_freezable_register(wait_queue_t *work_queue);
/* Part of the thread's wait condition, so a freeze ends its wait. */
int  system_sleep_freezing(void);
/* At the top of the thread's loop, holding no lock: parks while a freeze is on. */
void system_sleep_freezer_point(void);
/* The sleeping thread: 0 once every registered thread parked, -EBUSY (and thawed) at deadline_tick. */
int  kernel_threads_freeze(uint64_t deadline_tick);
/* Returns once every parked thread left its freezer point. */
void kernel_threads_thaw(void);
