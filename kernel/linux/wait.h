#pragma once
#include <stdint.h>
/* Minimal block/wake primitive for the Linux personality; see docs/linux-abi.md ("Blocking"). */

struct thread;

typedef struct linux_wait_entry {
    struct thread     *thread;
    int                woken;
    struct linux_wait_entry *next;
} linux_wait_entry_t;

typedef struct linux_wait_queue {
    linux_wait_entry_t *head;
} linux_wait_queue_t;

#define WAIT_WOKEN        0
#define WAIT_INTERRUPTED  (-4)    /* -EINTR: a signal is pending */
#define WAIT_TIMED_OUT    (-110)  /* -ETIMEDOUT */

/* Sleeps until woken, a signal arrives or the monotonic clock reaches deadline nanoseconds (0 = no deadline). */
int  linux_sleep_until(uint64_t deadline);
/* The same with a tick_count deadline (10 ms units). */
int  linux_sleep(uint64_t deadline_tick);
int  linux_wait_queue_sleep(linux_wait_queue_t *queue, uint64_t deadline_tick);
void linux_wait_queue_wake_all(linux_wait_queue_t *queue);
/* One sleep that only a wake-up or a fatal signal ends (Linux TASK_KILLABLE: vfork, execve); WAIT_INTERRUPTED once a kill is pending. */
int  linux_wait_queue_sleep_killable(linux_wait_queue_t *queue);

/* One queue for every I/O readiness change (pipes, sockets, eventfd, epoll); waiters re-check their condition. */
int  linux_io_wait(uint64_t deadline_tick);
void linux_io_notify(void);
/* Counts linux_io_notify calls; EPOLLET reports a ready file again only after new I/O. */
uint64_t linux_io_sequence(void);
