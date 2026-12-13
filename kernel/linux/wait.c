#include "wait.h"
#include "task.h"
#include "../../kernel/sched/sched.h"
#include "../../kernel/core/kernel_services.h"
#include "platform/system_timer.h"
#include <stddef.h>

static linux_wait_queue_t io_queue;

int linux_sleep_until(uint64_t deadline) {
    linux_thread_t *self = linux_current_thread();
    if (self && (signal_deliverable(self) || self->killed)) return WAIT_INTERRUPTED;
    if (deadline && system_timer_nanoseconds() >= deadline) return WAIT_TIMED_OUT;
    if (self) self->sleeping = 1;
    sched_block_current(deadline);
    if (self) self->sleeping = 0;
    if (self && (signal_deliverable(self) || self->killed)) return WAIT_INTERRUPTED;
    if (deadline && system_timer_nanoseconds() >= deadline) return WAIT_TIMED_OUT;
    return WAIT_WOKEN;
}

int linux_sleep(uint64_t deadline_tick) {
    return linux_sleep_until(deadline_tick * SYSTEM_TIMER_NANOSECONDS_PER_TICK);
}

/* Queues the calling thread's embedded entry (a thread sleeps on one queue at a time). */
static linux_wait_entry_t *queue_current_thread(linux_wait_queue_t *queue) {
    linux_wait_entry_t *entry = &linux_current_thread()->wait_entry;
    entry->thread = sched_current();
    entry->woken  = 0;
    entry->next   = queue->head;
    queue->head   = entry;
    return entry;
}

static void dequeue_entry(linux_wait_queue_t *queue, linux_wait_entry_t *entry) {
    linux_wait_entry_t **link = &queue->head;
    while (*link && *link != entry) link = &(*link)->next;
    if (*link) *link = entry->next;
}

int linux_wait_queue_sleep(linux_wait_queue_t *queue, uint64_t deadline_tick) {
    linux_wait_entry_t *entry = queue_current_thread(queue);
    int result = linux_sleep(deadline_tick);
    dequeue_entry(queue, entry);
    return entry->woken ? WAIT_WOKEN : result;
}

int linux_wait_queue_sleep_killable(linux_wait_queue_t *queue) {
    linux_thread_t *self = linux_current_thread();
    linux_wait_entry_t *entry = queue_current_thread(queue);
    self->sleeping = 1;
    if (!signal_fatal_pending(self)) sched_block_current(0);
    self->sleeping = 0;
    dequeue_entry(queue, entry);
    return signal_fatal_pending(self) ? WAIT_INTERRUPTED : WAIT_WOKEN;
}

void linux_wait_queue_wake_all(linux_wait_queue_t *queue) {
    for (linux_wait_entry_t *entry = queue->head; entry; entry = entry->next) {
        entry->woken = 1;
        sched_wake(entry->thread);
    }
}

int linux_io_wait(uint64_t deadline_tick) { return linux_wait_queue_sleep(&io_queue, deadline_tick); }
static uint64_t io_sequence;

uint64_t linux_io_sequence(void) { return io_sequence; }

void linux_io_notify(void) {
    io_sequence++;
    linux_wait_queue_wake_all(&io_queue);
    kernel_services_request(KERNEL_SERVICE_WAYLAND);   // the in-kernel Wayland server reads Unix sockets
}
