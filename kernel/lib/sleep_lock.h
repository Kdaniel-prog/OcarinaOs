/* kernel/lib/sleep_lock.h — mutual exclusion that blocks the waiting thread instead of spinning (see docs/filesystems.md). */
#pragma once
#include "sched/sched.h"

typedef struct {
    int          locked;
    wait_queue_t waiters;
} sleep_lock_t;

#define SLEEP_LOCK_INITIALIZER { 0, WAIT_QUEUE_INITIALIZER }

/* Runs under the scheduler lock, so the test-and-set is the acquisition itself. */
static inline int sleep_lock_try_acquire(void *context) {
    return __atomic_exchange_n(&((sleep_lock_t *)context)->locked, 1, __ATOMIC_ACQUIRE) == 0;
}

static inline void sleep_lock_acquire(sleep_lock_t *lock) {
    wait_queue_wait(&lock->waiters, sleep_lock_try_acquire, lock);
}

static inline void sleep_lock_release(sleep_lock_t *lock) {
    __atomic_store_n(&lock->locked, 0, __ATOMIC_RELEASE);
    wait_queue_wake_all(&lock->waiters);
}
