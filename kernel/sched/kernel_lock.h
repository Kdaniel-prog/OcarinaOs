/* kernel/sched/kernel_lock.h — the kernel lock: held by every thread while it runs kernel code (see docs/kernel/scheduler.md). */
#pragma once
#include <stdint.h>
#include "process.h"

/* Recursive; sleeps (FIFO hand-off) while another thread holds it. Thread context only, never in interrupt handlers. */
void     kernel_lock_acquire(void);
int      kernel_lock_held(void);
/* Drops one level taken by kernel_lock_acquire; at depth 0 the lock passes on. */
void     kernel_lock_release(void);
/* Drops every level; called on the way back to user mode. */
void     kernel_lock_release_all(void);
/* The scheduler drops the lock while a thread is switched out and takes it back with the same depth. */
uint32_t kernel_lock_release_for_switch(thread_t *thread);
void     kernel_lock_reacquire(thread_t *thread, uint32_t depth);
