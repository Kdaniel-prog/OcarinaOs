/* kernel/sched/sched.h — SMP EEVDF scheduler, blocking and wait queues (see docs/scheduler.md). */
#pragma once
#include "process.h"
#include "cpu/spinlock.h"
#include "cpu/trap_frame.h"

#define SCHED_NICE_MINIMUM (-20)
#define SCHED_NICE_MAXIMUM 19

/* Needs system_timer_initialize(); makes kmain the bootstrap CPU's idle thread and gives it the kernel lock. */
void sched_init(void);
/* Every CPU's boot context ends here: run ready threads, steal work, hlt with the tick stopped when there is none. */
void sched_idle(void);
/* Kernel-thread self-test: the interrupt flag is saved per thread across switches; prints the result. */
void sched_self_test(void);

/* Scheduling defaults for a new thread: nice value and affinity are inherited from the calling thread. */
void sched_initialize_thread(thread_t *thread);
/* New threads start in thread_entry_trampoline, which calls entry with interrupts enabled and the kernel lock held. */
void sched_prepare_thread_context(thread_t *thread, uint8_t *stack_top, void (*entry)(void));
void sched_add_thread(thread_t *thread);

thread_t *sched_current(void);
void      sched_yield(void);
/* Block until sched_wake() or until the monotonic deadline in nanoseconds (0 = none). May return early: re-check. */
void      sched_block_current(uint64_t deadline);
/* Make a blocked thread runnable; safe from interrupt handlers and other CPUs. */
void      sched_wake(thread_t *thread);
/* CPU time in nanoseconds, including the running slice when thread is the caller. */
uint64_t  sched_thread_runtime(const thread_t *thread);
/* Takes the list of dead threads that have left every CPU (linked by finished_next); the caller frees them. */
thread_t *sched_take_finished_threads(void);
/* Called (interrupts off, no lock held) each time a thread joins that list; see docs/scheduler.md ("Thread teardown"). */
void      sched_set_thread_finished_hook(void (*hook)(void));

uint32_t sched_current_cpu(void);
uint64_t sched_online_cpu_mask(void);
/* Threads running or ready on every online CPU, idle threads not counted (memory pressure "full"). */
uint32_t sched_busy_threads(void);
/* Returns 0, or -1 when the mask names no online CPU; a running thread moves at its next reschedule. */
int      sched_set_affinity(thread_t *thread, uint64_t mask);
void     sched_set_nice(thread_t *thread, int nice);
/* Linux sched_prio_to_weight for nice (clamped to -20..19). */
uint32_t sched_nice_weight(int nice);

/* CPU group of a cgroup: weight scaling and cpu.max bandwidth (see docs/scheduler.md, "CPU groups"). */
typedef struct sched_group {
    struct sched_group *parent;
    uint32_t   weight;                  // 1024 = neutral; scales the weights of the group's threads
    uint32_t   throttled_in_period;
    uint64_t   quota_nanoseconds;       // cpu.max run time per period, 0 = no limit
    uint64_t   period_nanoseconds;
    uint64_t   period_end;              // periods start lazily when the group runs
    uint64_t   period_usage;
    uint64_t   usage_nanoseconds;       // all CPU time of the group and its descendants
    uint64_t   periods, throttled_periods, throttled_nanoseconds;
    spinlock_t lock;
} sched_group_t;

void sched_group_initialize(sched_group_t *group, sched_group_t *parent);
/* quota 0 removes the limit; takes effect from the next period. */
void sched_group_set_bandwidth(sched_group_t *group, uint64_t quota_nanoseconds, uint64_t period_nanoseconds);
/* Moves thread into group (or recomputes its weight after the group's weight changed), keeping its lag. */
void sched_set_group(thread_t *thread, sched_group_t *group);

/* Asks cpu to run the scheduler soon (an IPI unless it is the caller); safe from any context. */
void     sched_request_reschedule(uint32_t cpu);
/* Frequency governor input (Linux cpufreq_update_util): runs on cpu at every scheduler event, interrupts off, run queue locked. */
void     sched_set_utilization_hook(void (*hook)(uint32_t cpu, uint32_t utilization, uint64_t now));

/* Called by the timer interrupt; returns the next scheduler deadline for this CPU (0 = none, the CPU is idle). */
uint64_t sched_timer_tick(uint64_t now);
/* Personality work on the way back to user mode after an interrupt: pending() is a cheap racy check, work() runs under the kernel lock. */
void     sched_set_user_return_hooks(int (*pending)(thread_t *thread), void (*work)(trap_frame_t *frame));

// Assembly context switch (context_switch.asm): saves RFLAGS and callee-saved registers on the old stack.
extern void context_switch(uint64_t *old_stack_pointer, uint64_t new_stack_pointer, uint64_t new_cr3);

// Wait queues: block until condition(context) is true; drivers wake waiters from interrupt handlers (docs/scheduler.md).
typedef struct wait_queue_entry {
    thread_t                *thread;
    int                    (*condition)(void *context);
    void                    *context;
    struct wait_queue_entry *previous, *next;
    uint32_t                 queued;
    uint32_t                 exclusive;   // woken one at a time by wait_queue_hand_off (Linux WQ_FLAG_EXCLUSIVE)
    volatile uint32_t        granted;     // handed the condition by wait_queue_hand_off
} wait_queue_entry_t;

typedef struct {
    spinlock_t          lock;
    wait_queue_entry_t *head, *tail;      // other waiters first, exclusive waiters at the tail in FIFO order
} wait_queue_t;

#define WAIT_QUEUE_INITIALIZER { SPINLOCK_INITIALIZER, NULL, NULL }

/* condition runs with the queue lock held and interrupts off: keep it a cheap read. */
void wait_queue_wait(wait_queue_t *queue, int (*condition)(void *context), void *context);
/* Same, but gives up once tick_count reaches deadline_tick (0 = never); returns the final condition value. */
int  wait_queue_wait_timeout(wait_queue_t *queue, int (*condition)(void *context), void *context, uint64_t deadline_tick);
/* An exclusive waiter: only wait_queue_hand_off wakes it, one waiter per call. */
void wait_queue_wait_exclusive(wait_queue_t *queue, int (*condition)(void *context), void *context);
void wait_queue_wake_all(wait_queue_t *queue);
/* Wakes the first exclusive waiter with its condition granted; with none, runs no_waiter(context) under the queue lock. */
void wait_queue_hand_off(wait_queue_t *queue, void (*no_waiter)(void *context), void *context);
/* Sleeps until tick_count reaches deadline_tick; the idle context halts instead of blocking. */
void sched_sleep_until(uint64_t deadline_tick);
