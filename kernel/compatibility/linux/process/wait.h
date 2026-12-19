#pragma once
#include <stdint.h>
#include "hal/cpu/spinlock.h"
/* Wait queues and poll tables for the Linux personality; see docs/kernel/linux-abi.md ("Blocking"). */

struct thread;
struct linux_wait_entry;

#define LINUX_WAKE_ALL (-1)   /* wake-up events: every POLL* bit */

/* Called for each entry of a woken queue; returns 1 when it woke someone (an exclusive wake-up stops there). */
typedef int (*linux_wake_function_t)(struct linux_wait_entry *entry, int events);

typedef struct linux_wait_entry {
    struct thread           *thread;     /* woken when wake is NULL */
    linux_wake_function_t    wake;
    int                      woken;
    int                      exclusive;  /* EPOLLEXCLUSIVE: only the first exclusive entry that wakes is woken */
    int                      needs_kernel_lock;   /* wake runs under the kernel lock: a waker without it defers the queue */
    struct linux_wait_entry *next;
    struct linux_wait_entry *previous;
} linux_wait_entry_t;

/* lock (interrupts off) guards the entries; wake functions run under it, so they must not sleep. */
typedef struct linux_wait_queue {
    spinlock_t               lock;
    linux_wait_entry_t      *head;            /* non-exclusive entries first, exclusive ones at the tail */
    linux_wait_entry_t      *tail;
    struct linux_wait_queue *deferred_next;   /* on the list the services thread wakes */
    struct linux_wait_queue *deferred_previous;
    int                      deferred_events; /* nonzero while on that list */
} linux_wait_queue_t;

#define WAIT_WOKEN        0
#define WAIT_INTERRUPTED  (-4)    /* -EINTR: a signal is pending */
#define WAIT_TIMED_OUT    (-110)  /* -ETIMEDOUT */

/* Sleeps until woken, a signal arrives or the monotonic clock reaches deadline nanoseconds (0 = no deadline). */
int  linux_sleep_until(uint64_t deadline);
/* The same with a tick_count deadline (10 ms units). */
int  linux_sleep(uint64_t deadline_tick);
int  linux_wait_queue_sleep(linux_wait_queue_t *queue, uint64_t deadline_tick);
/* Queues the caller first, then sleeps unless ready(context): a wake-up between the check and the sleep is not lost. */
int  linux_wait_queue_sleep_unless(linux_wait_queue_t *queue, uint64_t deadline_tick, int (*ready)(void *context), void *context);
/* One sleep, skipped when ready(context) holds once queued, that only a wake-up or a fatal signal ends (Linux TASK_KILLABLE: vfork,
   execve); WAIT_INTERRUPTED once a kill is pending. */
int  linux_wait_queue_sleep_killable(linux_wait_queue_t *queue, int (*ready)(void *context), void *context);

void linux_wait_queue_add(linux_wait_queue_t *queue, linux_wait_entry_t *entry);
void linux_wait_queue_remove(linux_wait_queue_t *queue, linux_wait_entry_t *entry);
/* Runs the entries interested in events: every non-exclusive one and the first exclusive one that wakes. */
void linux_wait_queue_wake(linux_wait_queue_t *queue, int events);
void linux_wait_queue_wake_all(linux_wait_queue_t *queue);
/* For interrupt handlers and timer callbacks, which cannot take the kernel lock: the services thread wakes the queue. */
void linux_wait_queue_wake_deferred(linux_wait_queue_t *queue, int events);
/* Must run before memory holding a queue that may be on the deferred list is freed. */
void linux_wait_queue_destroy(linux_wait_queue_t *queue);
/* Services thread: wakes every queue an interrupt handler deferred. */
void linux_wait_run_deferred(void);

/* Linux poll_table: a poll operation registers every wait queue its readiness depends on. */
typedef struct poll_table {
    void (*register_queue)(struct poll_table *table, linux_wait_queue_t *queue);
} poll_table_t;

static inline void poll_wait(poll_table_t *table, linux_wait_queue_t *queue) {
    if (table) table->register_queue(table, queue);
}
