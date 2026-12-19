#include "wait.h"
#include "task.h"
#include "sched/sched.h"
#include "core/kernel_services.h"
#include "sched/kernel_lock.h"
#include "hal/platform/time/system_timer.h"
#include "hal/cpu/spinlock.h"
#include <stddef.h>

static int wake_reason(linux_thread_t *self, uint64_t deadline) {
    if (self && (signal_deliverable(self) || self->killed)) return WAIT_INTERRUPTED;
    if (deadline && system_timer_nanoseconds() >= deadline) return WAIT_TIMED_OUT;
    return WAIT_WOKEN;
}

/* sleeping is published before the checks; linux_thread_kick pairs with it (docs/kernel/scheduler.md, "Kicking a thread"). */
int linux_sleep_until(uint64_t deadline) {
    linux_thread_t *self = linux_current_thread();
    if (self) __atomic_store_n(&self->sleeping, 1, __ATOMIC_SEQ_CST);
    int reason = wake_reason(self, deadline);
    if (reason == WAIT_WOKEN) {
        sched_block_current(deadline);
        reason = wake_reason(self, deadline);
    }
    if (self) __atomic_store_n(&self->sleeping, 0, __ATOMIC_RELEASE);
    return reason;
}

int linux_sleep(uint64_t deadline_tick) {
    return linux_sleep_until(deadline_tick * SYSTEM_TIMER_NANOSECONDS_PER_TICK);
}

static void entry_link(linux_wait_queue_t *queue, linux_wait_entry_t *entry) {
    if (entry->exclusive) {
        entry->next     = NULL;
        entry->previous = queue->tail;
        if (queue->tail) queue->tail->next = entry;
        else queue->head = entry;
        queue->tail = entry;
        return;
    }
    entry->previous = NULL;
    entry->next     = queue->head;
    if (queue->head) queue->head->previous = entry;
    else queue->tail = entry;
    queue->head = entry;
}

void linux_wait_queue_add(linux_wait_queue_t *queue, linux_wait_entry_t *entry) {
    uint64_t flags = spinlock_acquire_save(&queue->lock);
    entry_link(queue, entry);
    spinlock_release_restore(&queue->lock, flags);
}

static void entry_unlink(linux_wait_queue_t *queue, linux_wait_entry_t *entry) {
    if (entry->previous) entry->previous->next = entry->next;
    else queue->head = entry->next;
    if (entry->next) entry->next->previous = entry->previous;
    else queue->tail = entry->previous;
    entry->next = entry->previous = NULL;
}

void linux_wait_queue_remove(linux_wait_queue_t *queue, linux_wait_entry_t *entry) {
    uint64_t flags = spinlock_acquire_save(&queue->lock);
    entry_unlink(queue, entry);
    spinlock_release_restore(&queue->lock, flags);
}

static int thread_wake(linux_wait_entry_t *entry) {
    __atomic_store_n(&entry->woken, 1, __ATOMIC_RELEASE);
    sched_wake(entry->thread);
    return 1;
}

typedef enum { WAKE_ALL_ENTRIES, WAKE_UNLOCKED_ENTRIES, WAKE_LOCKED_ENTRIES } wake_selection_t;

/* Wakes the selected entries; returns 1 when WAKE_UNLOCKED_ENTRIES skipped an entry that needs the kernel lock. */
static int queue_wake(linux_wait_queue_t *queue, int events, wake_selection_t selection) {
    int skipped = 0;
    uint64_t flags = spinlock_acquire_save(&queue->lock);
    for (linux_wait_entry_t *entry = queue->head, *next; entry; entry = next) {
        next = entry->next;
        if (selection == WAKE_UNLOCKED_ENTRIES && entry->needs_kernel_lock) { skipped = 1; continue; }
        if (selection == WAKE_LOCKED_ENTRIES && !entry->needs_kernel_lock) continue;
        int woke = entry->wake ? entry->wake(entry, events) : thread_wake(entry);
        if (woke && entry->exclusive) break;
    }
    spinlock_release_restore(&queue->lock, flags);
    return skipped;
}

/* Entries that need the kernel lock are left to the services thread when the waker does not hold it. */
void linux_wait_queue_wake(linux_wait_queue_t *queue, int events) {
    if (kernel_lock_held()) queue_wake(queue, events, WAKE_ALL_ENTRIES);
    else if (queue_wake(queue, events, WAKE_UNLOCKED_ENTRIES)) linux_wait_queue_wake_deferred(queue, events);
}

void linux_wait_queue_wake_all(linux_wait_queue_t *queue) { linux_wait_queue_wake(queue, LINUX_WAKE_ALL); }

/* Queues the calling thread's embedded entry (a thread sleeps on one such queue at a time). */
static linux_wait_entry_t *queue_current_thread(linux_wait_queue_t *queue) {
    linux_wait_entry_t *entry = &linux_current_thread()->wait_entry;
    *entry = (linux_wait_entry_t){ .thread = sched_current() };
    linux_wait_queue_add(queue, entry);
    return entry;
}

int linux_wait_queue_sleep(linux_wait_queue_t *queue, uint64_t deadline_tick) {
    linux_wait_entry_t *entry = queue_current_thread(queue);
    int result = linux_sleep(deadline_tick);
    linux_wait_queue_remove(queue, entry);
    return entry->woken ? WAIT_WOKEN : result;
}

int linux_wait_queue_sleep_unless(linux_wait_queue_t *queue, uint64_t deadline_tick, int (*ready)(void *context), void *context) {
    linux_wait_entry_t *entry = queue_current_thread(queue);
    int result = ready(context) ? WAIT_WOKEN : linux_sleep(deadline_tick);
    linux_wait_queue_remove(queue, entry);
    return entry->woken ? WAIT_WOKEN : result;
}

int linux_wait_queue_sleep_killable(linux_wait_queue_t *queue, int (*ready)(void *context), void *context) {
    linux_thread_t *self = linux_current_thread();
    linux_wait_entry_t *entry = queue_current_thread(queue);
    __atomic_store_n(&self->sleeping, 1, __ATOMIC_SEQ_CST);
    if (!signal_fatal_pending(self) && !ready(context)) sched_block_current(0);
    __atomic_store_n(&self->sleeping, 0, __ATOMIC_RELEASE);
    linux_wait_queue_remove(queue, entry);
    return signal_fatal_pending(self) ? WAIT_INTERRUPTED : WAIT_WOKEN;
}

static linux_wait_queue_t *deferred_first;
static linux_wait_queue_t *deferred_running;   /* the queue the services thread wakes now, outside deferred_lock */
static spinlock_t          deferred_lock = SPINLOCK_INITIALIZER;
static wait_queue_t        deferred_done = WAIT_QUEUE_INITIALIZER;   /* destroyers of deferred_running */

static void deferred_unlink(linux_wait_queue_t *queue) {
    if (queue->deferred_previous) queue->deferred_previous->deferred_next = queue->deferred_next;
    else deferred_first = queue->deferred_next;
    if (queue->deferred_next) queue->deferred_next->deferred_previous = queue->deferred_previous;
    queue->deferred_next = queue->deferred_previous = NULL;
}

void linux_wait_queue_wake_deferred(linux_wait_queue_t *queue, int events) {
    uint64_t flags = spinlock_acquire_save(&deferred_lock);
    if (!queue->deferred_events) {
        queue->deferred_previous = NULL;
        queue->deferred_next     = deferred_first;
        if (deferred_first) deferred_first->deferred_previous = queue;
        deferred_first = queue;
    }
    queue->deferred_events |= events;
    spinlock_release_restore(&deferred_lock, flags);
    kernel_services_request(KERNEL_SERVICE_IO_NOTIFY);
}

static int deferred_wake_finished(void *queue) { return __atomic_load_n(&deferred_running, __ATOMIC_ACQUIRE) != queue; }

/* A queue the services thread is waking right now is freed only after that wake. */
void linux_wait_queue_destroy(linux_wait_queue_t *queue) {
    if (!__atomic_load_n(&queue->deferred_events, __ATOMIC_ACQUIRE) && deferred_wake_finished(queue)) return;   /* no shared lock for the common case */
    uint64_t flags = spinlock_acquire_save(&deferred_lock);
    if (queue->deferred_events) deferred_unlink(queue);
    queue->deferred_events = 0;
    spinlock_release_restore(&deferred_lock, flags);
    if (!deferred_wake_finished(queue)) wait_queue_wait(&deferred_done, deferred_wake_finished, queue);
}

static linux_wait_queue_t *deferred_take(int *events) {
    uint64_t flags = spinlock_acquire_save(&deferred_lock);
    linux_wait_queue_t *queue = deferred_first;
    *events = queue ? queue->deferred_events : 0;
    if (queue) { deferred_unlink(queue); queue->deferred_events = 0; }
    __atomic_store_n(&deferred_running, queue, __ATOMIC_RELEASE);
    spinlock_release_restore(&deferred_lock, flags);
    return queue;
}

/* Runs without the kernel lock; entries that need it (io_uring poll hooks) are woken in a second pass under it. */
void linux_wait_run_deferred(void) {
    int events;
    for (linux_wait_queue_t *queue; (queue = deferred_take(&events)); ) {
        if (queue_wake(queue, events, WAKE_UNLOCKED_ENTRIES)) {
            kernel_lock_acquire();
            queue_wake(queue, events, WAKE_LOCKED_ENTRIES);
            kernel_lock_release();
        }
        __atomic_store_n(&deferred_running, NULL, __ATOMIC_RELEASE);
        wait_queue_wake_all(&deferred_done);
    }
}
