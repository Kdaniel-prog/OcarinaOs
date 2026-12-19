/* kernel/lib/locks/recursive_lock.h — a sleeping mutex its owner may take again (see docs/kernel/scheduler.md, "Lock order"). */
#pragma once
#include "lib/locks/sleep_lock.h"

/* FIFO hand-off like sleep_lock_t; thread context only, never in interrupt handlers or under a spinlock. */
typedef struct {
    sleep_lock_t mutex;
    thread_t    *owner;
    uint32_t     depth;
} recursive_lock_t;

#define RECURSIVE_LOCK_INITIALIZER { SLEEP_LOCK_INITIALIZER, NULL, 0 }

void     recursive_lock_acquire(recursive_lock_t *lock);
void     recursive_lock_release(recursive_lock_t *lock);
int      recursive_lock_held(const recursive_lock_t *lock);
/* Drops every level before a sleep and returns the depth (0 when not held); recursive_lock_reacquire takes it back. */
uint32_t recursive_lock_release_all(recursive_lock_t *lock);
void     recursive_lock_reacquire(recursive_lock_t *lock, uint32_t depth);
