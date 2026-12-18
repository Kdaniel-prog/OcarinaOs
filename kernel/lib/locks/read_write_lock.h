/* kernel/lib/locks/read_write_lock.h — sleeping reader-writer lock: many readers or one writer, writers first (see docs/kernel/scheduler.md). */
#pragma once
#include "sched/sched.h"

/* state: reader count, the writer bit, waiting writers, and a bit that says sleepers need a wake-up. */
#define READ_WRITE_LOCK_READERS         0x00000000FFFFFFFFULL
#define READ_WRITE_LOCK_WRITER          (1ULL << 32)
#define READ_WRITE_LOCK_WAITING_WRITER  (1ULL << 33)
#define READ_WRITE_LOCK_WAITING_WRITERS (0x3FFFFFFFULL << 33)
#define READ_WRITE_LOCK_SLEEPERS        (1ULL << 63)

typedef struct {
    uint64_t     state;
    wait_queue_t waiters;
} read_write_lock_t;

#define READ_WRITE_LOCK_INITIALIZER { 0, WAIT_QUEUE_INITIALIZER }

static inline void read_write_lock_initialize(read_write_lock_t *lock) {
    *lock = (read_write_lock_t)READ_WRITE_LOCK_INITIALIZER;
}

/* A reader enters while no writer holds or waits; a failed try under the queue lock marks a sleeper. */
static inline int read_write_lock_read_try(read_write_lock_t *lock) {
    uint64_t state = __atomic_load_n(&lock->state, __ATOMIC_RELAXED);
    while (!(state & (READ_WRITE_LOCK_WRITER | READ_WRITE_LOCK_WAITING_WRITERS))) {
        if (__atomic_compare_exchange_n(&lock->state, &state, state + 1, 1, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return 1;
    }
    return 0;
}

static inline int read_write_lock_write_try(read_write_lock_t *lock) {
    uint64_t state = __atomic_load_n(&lock->state, __ATOMIC_RELAXED);
    while (!(state & (READ_WRITE_LOCK_WRITER | READ_WRITE_LOCK_READERS))) {
        if (__atomic_compare_exchange_n(&lock->state, &state, state | READ_WRITE_LOCK_WRITER, 1, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
            return 1;
    }
    return 0;
}

/* Conditions run under the queue lock. In one compare-and-swap they either take the lock or, while it is held, set the
   sleeper bit, so the holder that frees it later must wake the queue, which waits for that lock. */
static inline int read_write_lock_take_or_mark(read_write_lock_t *lock, int writer) {
    uint64_t busy = writer ? READ_WRITE_LOCK_WRITER | READ_WRITE_LOCK_READERS
                           : READ_WRITE_LOCK_WRITER | READ_WRITE_LOCK_WAITING_WRITERS;
    uint64_t state = __atomic_load_n(&lock->state, __ATOMIC_SEQ_CST);
    for (;;) {
        uint64_t next;
        if (!(state & busy)) next = writer ? (state - READ_WRITE_LOCK_WAITING_WRITER) | READ_WRITE_LOCK_WRITER : state + 1;
        else if (state & READ_WRITE_LOCK_SLEEPERS) return 0;
        else next = state | READ_WRITE_LOCK_SLEEPERS;
        if (__atomic_compare_exchange_n(&lock->state, &state, next, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
            return !(state & busy);
    }
}

static inline int read_write_lock_read_condition(void *context) { return read_write_lock_take_or_mark(context, 0); }

/* A waiting writer leaves the waiting count in the same step that makes it the owner. */
static inline int read_write_lock_write_condition(void *context) { return read_write_lock_take_or_mark(context, 1); }

static inline void read_write_lock_read(read_write_lock_t *lock) {
    if (!read_write_lock_read_try(lock)) wait_queue_wait(&lock->waiters, read_write_lock_read_condition, lock);
}

static inline void read_write_lock_write(read_write_lock_t *lock) {
    if (read_write_lock_write_try(lock)) return;
    __atomic_fetch_add(&lock->state, READ_WRITE_LOCK_WAITING_WRITER, __ATOMIC_SEQ_CST);
    wait_queue_wait(&lock->waiters, read_write_lock_write_condition, lock);
}

/* The last holder out wakes every sleeper; each one tries again and the losers sleep again. */
static inline void read_write_lock_wake(read_write_lock_t *lock, uint64_t state) {
    if (state & (READ_WRITE_LOCK_WRITER | READ_WRITE_LOCK_READERS)) return;
    if (!(state & READ_WRITE_LOCK_SLEEPERS)) return;
    __atomic_fetch_and(&lock->state, ~READ_WRITE_LOCK_SLEEPERS, __ATOMIC_SEQ_CST);
    wait_queue_wake_all(&lock->waiters);
}

static inline void read_write_lock_read_release(read_write_lock_t *lock) {
    read_write_lock_wake(lock, __atomic_sub_fetch(&lock->state, 1, __ATOMIC_SEQ_CST));
}

static inline void read_write_lock_write_release(read_write_lock_t *lock) {
    read_write_lock_wake(lock, __atomic_and_fetch(&lock->state, ~READ_WRITE_LOCK_WRITER, __ATOMIC_SEQ_CST));
}
