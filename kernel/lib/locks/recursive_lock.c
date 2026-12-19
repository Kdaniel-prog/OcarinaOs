/* kernel/lib/locks/recursive_lock.c — a sleeping mutex its owner may take again (see docs/kernel/scheduler.md, "Lock order"). */
#include "recursive_lock.h"

void recursive_lock_acquire(recursive_lock_t *lock) {
    thread_t *self = sched_current();
    if (__atomic_load_n(&lock->owner, __ATOMIC_RELAXED) == self) { lock->depth++; return; }
    sleep_lock_acquire(&lock->mutex);
    __atomic_store_n(&lock->owner, self, __ATOMIC_RELAXED);
    lock->depth = 1;
}

void recursive_lock_release(recursive_lock_t *lock) {
    if (--lock->depth) return;
    __atomic_store_n(&lock->owner, NULL, __ATOMIC_RELAXED);
    sleep_lock_release(&lock->mutex);
}

int recursive_lock_held(const recursive_lock_t *lock) { return __atomic_load_n(&lock->owner, __ATOMIC_RELAXED) == sched_current(); }

uint32_t recursive_lock_release_all(recursive_lock_t *lock) {
    if (!recursive_lock_held(lock)) return 0;
    uint32_t held = lock->depth;
    lock->depth = 1;
    recursive_lock_release(lock);
    return held;
}

void recursive_lock_reacquire(recursive_lock_t *lock, uint32_t held) {
    if (!held) return;
    recursive_lock_acquire(lock);
    lock->depth = held;
}
