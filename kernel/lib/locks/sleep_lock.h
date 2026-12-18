/* kernel/lib/locks/sleep_lock.h — mutual exclusion that blocks the waiting thread, FIFO with hand-off (see docs/kernel/scheduler.md). */
#pragma once
#include "sched/sched.h"

typedef struct {
    int          locked;
    wait_queue_t waiters;
} sleep_lock_t;

#define SLEEP_LOCK_INITIALIZER { 0, WAIT_QUEUE_INITIALIZER }

/* Runs under the wait-queue lock, so the test-and-set is the acquisition itself. */
static inline int sleep_lock_try_acquire(void *context) {
    return __atomic_exchange_n(&((sleep_lock_t *)context)->locked, 1, __ATOMIC_ACQUIRE) == 0;
}

static inline void sleep_lock_unlock(void *context) {
    __atomic_store_n(&((sleep_lock_t *)context)->locked, 0, __ATOMIC_RELEASE);
}

static inline void sleep_lock_acquire(sleep_lock_t *lock) {
    wait_queue_wait_exclusive(&lock->waiters, sleep_lock_try_acquire, lock);
}

/* The lock passes straight to the longest waiter (no thundering herd, no barging); it is only unlocked when nobody waits. */
static inline void sleep_lock_release(sleep_lock_t *lock) {
    wait_queue_hand_off(&lock->waiters, sleep_lock_unlock, lock);
}
