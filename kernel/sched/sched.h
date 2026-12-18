/* kernel/sched/sched.h — SMP EEVDF scheduler, blocking and wait queues (see docs/kernel/scheduler.md). */
#pragma once
#include "process.h"
#include "hal/cpu/spinlock.h"
#include "hal/cpu/trap_frame.h"
#include "pressure_group.h"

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
/* A user-mode run of nanoseconds ended on this CPU: /proc/stat splits busy time into user and system with it. */
void      sched_charge_user_time(uint64_t nanoseconds);
typedef struct sched_cpu_statistics {
    uint64_t busy_nanoseconds;   /* threads ran, idle excluded */
    uint64_t user_nanoseconds;   /* the part of it in user mode */
    uint64_t context_switches;
} sched_cpu_statistics_t;
void      sched_cpu_statistics(uint32_t cpu, sched_cpu_statistics_t *statistics);
/* Takes the list of dead threads that have left every CPU (linked by finished_next); the caller frees them. */
thread_t *sched_take_finished_threads(void);
/* Called (interrupts off, no lock held) each time a thread joins that list; see docs/kernel/scheduler.md ("Thread teardown"). */
void      sched_set_thread_finished_hook(void (*hook)(void));

uint32_t sched_current_cpu(void);
uint64_t sched_online_cpu_mask(void);
/* Threads running or ready on every online CPU, idle threads not counted (memory pressure "full"). */
uint32_t sched_busy_threads(void);
/* Returns 0, or -1 when the mask names no online CPU; a running thread moves at its next reschedule. */
int      sched_set_affinity(thread_t *thread, uint64_t mask);
/* cpuset.cpus.effective of the thread's cgroup: the thread runs on those CPUs and its affinity mask ones; the mask itself stays what the thread asked for. */
void     sched_set_cpuset(thread_t *thread, uint64_t mask);
/* The CPUs the thread may run on now: affinity and cpuset, online ones only. */
uint64_t sched_thread_cpus(const thread_t *thread);
void     sched_set_nice(thread_t *thread, int nice);
/* Linux sched_prio_to_weight for nice (clamped to -20..19). */
uint32_t sched_nice_weight(int nice);

/* EEVDF queue of entities: a CPU's root queue, or one group's queue on one CPU (Linux cfs_rq). */
typedef struct sched_queue {
    balanced_tree_t     ready;                // queued entities, the running path included, by virtual deadline
    uint64_t            total_weight;
    int64_t             weighted_vruntime;    // sum of weight * (vruntime - zero_vruntime)
    int64_t             zero_vruntime;
    uint32_t            entity_count;
    uint32_t            thread_count;         // runnable threads here and below (Linux h_nr_running)
    uint32_t            depth;                // 0 for a CPU's root queue
    struct sched_queue *parent;               // NULL for a root queue
    sched_entity_t     *entity;               // the group entity standing for this queue in parent
    struct sched_group *group;
} sched_queue_t;

typedef struct {
    sched_entity_t entity;
    sched_queue_t  queue;
} sched_group_cpu_t;

/* CPU group of a cgroup: hierarchical EEVDF entities, cpu.max bandwidth and pressure (see docs/kernel/scheduler.md, "CPU groups"). */
typedef struct sched_group {
    struct sched_group *parent;               // NULL for the root group, whose threads use the CPUs' root queues
    sched_group_cpu_t  *cpus;                 // per CPU, cpu_count entries; NULL for the root group
    uint32_t   cpu_count;
    uint32_t   weight;                        // 1024 = cpu.weight 100; split across CPUs by runnable threads
    uint32_t   runnable_threads;              // on all CPUs together
    uint32_t   throttled_in_period;
    uint64_t   quota_nanoseconds;             // cpu.max run time per period, 0 = no limit
    uint64_t   period_nanoseconds;
    uint64_t   period_end;                    // periods start lazily when the group runs
    uint64_t   period_usage;
    uint64_t   usage_nanoseconds;             // all CPU time of the group and its descendants
    uint64_t   periods, throttled_periods, throttled_nanoseconds;
    spinlock_t lock;
    pressure_group_t pressure;
} sched_group_t;

/* 0, or -1 when the per-CPU queues cannot be allocated (thread context). */
int  sched_group_initialize(sched_group_t *group, sched_group_t *parent);
/* No thread may use group any more. */
void sched_group_destroy(sched_group_t *group);
/* quota 0 removes the limit; takes effect from the next period. */
void sched_group_set_bandwidth(sched_group_t *group, uint64_t quota_nanoseconds, uint64_t period_nanoseconds);
void sched_group_set_weight(sched_group_t *group, uint32_t weight);
/* Moves thread into group, keeping its lag. */
void sched_set_group(thread_t *thread, sched_group_t *group);
/* The current thread stalls on memory or I/O until the matching end (pressure files; the memory agent's PSI hook). */
void sched_pressure_stall_begin(pressure_resource_t resource);
void sched_pressure_stall_end(pressure_resource_t resource);

/* Thread context: moves an AP's threads and timers away and parks it (docs/kernel/scheduler.md); 0, -EINVAL or -EBUSY. */
int      sched_cpu_offline(uint32_t cpu);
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

// Wait queues: block until condition(context) is true; drivers wake waiters from interrupt handlers (docs/kernel/scheduler.md).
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
