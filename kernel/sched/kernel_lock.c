/* kernel/sched/kernel_lock.c — sleeping kernel lock with FIFO hand-off; see docs/kernel/scheduler.md ("Kernel lock"). */
#include "kernel_lock.h"
#include "sched.h"
#include <stddef.h>

static spinlock_t guard = SPINLOCK_INITIALIZER;
static thread_t *volatile owner;
static thread_t *waiters_head;
static thread_t *waiters_tail;

/* A releaser hands ownership straight to the first waiter, so a woken waiter never competes again. */
static void take_ownership(thread_t *self) {
    uint64_t flags = spinlock_acquire_save(&guard);
    if (!owner) {
        owner = self;
        spinlock_release_restore(&guard, flags);
        return;
    }
    self->kernel_lock_next = NULL;
    if (waiters_tail) waiters_tail->kernel_lock_next = self;
    else waiters_head = self;
    waiters_tail = self;
    spinlock_release_restore(&guard, flags);
    while (__atomic_load_n(&owner, __ATOMIC_ACQUIRE) != self) sched_block_current(0);
}

static void give_ownership(void) {
    uint64_t flags = spinlock_acquire_save(&guard);
    thread_t *next = waiters_head;
    if (next) {
        waiters_head = next->kernel_lock_next;
        if (!waiters_head) waiters_tail = NULL;
    }
    __atomic_store_n(&owner, next, __ATOMIC_RELEASE);
    spinlock_release_restore(&guard, flags);
    if (next) sched_wake(next);
}

void kernel_lock_acquire(void) {
    thread_t *self = sched_current();
    if (self->kernel_lock_depth) {
        self->kernel_lock_depth++;
        return;
    }
    take_ownership(self);
    self->kernel_lock_depth = 1;
}

int kernel_lock_held(void) { return sched_current()->kernel_lock_depth != 0; }

void kernel_lock_release(void) {
    thread_t *self = sched_current();
    if (--self->kernel_lock_depth) return;
    give_ownership();
}

void kernel_lock_release_all(void) {
    thread_t *self = sched_current();
    if (!self->kernel_lock_depth) return;
    self->kernel_lock_depth = 0;
    give_ownership();
}

uint32_t kernel_lock_release_for_switch(thread_t *thread) {
    uint32_t depth = thread->kernel_lock_depth;
    if (depth) {
        thread->kernel_lock_depth = 0;
        give_ownership();
    }
    return depth;
}

void kernel_lock_reacquire(thread_t *thread, uint32_t depth) {
    if (!depth) return;
    take_ownership(thread);
    thread->kernel_lock_depth = depth;
}
