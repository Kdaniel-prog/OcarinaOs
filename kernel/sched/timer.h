/* kernel/sched/timer.h — per-CPU timer queues on the one-shot LAPIC timer (see docs/kernel/scheduler.md). */
#pragma once
#include <stdint.h>
#include "lib/data_structures/balanced_tree.h"

#define TIMER_EVENT_NOT_ARMED (-1)

typedef struct timer_event {
    balanced_tree_node_t node;
    uint64_t             deadline;     // monotonic nanoseconds
    /* Runs in interrupt context with interrupts off and no lock held; may re-arm the timer. */
    void               (*expire)(struct timer_event *timer);
    volatile int32_t     queue_cpu;    // CPU whose queue holds the timer, TIMER_EVENT_NOT_ARMED otherwise
    volatile uint32_t    running;      // expire() runs now; timer_event_cancel waits for it
} timer_event_t;

/* Registers the LAPIC timer vector; needs system_timer_initialize(). */
void timer_initialize(void);
void timer_event_initialize(timer_event_t *timer, void (*expire)(timer_event_t *timer));
/* Queue the timer on the calling CPU, O(log n); an armed timer is moved. */
void timer_event_arm(timer_event_t *timer, uint64_t deadline);
/* Safe from any CPU, O(log n); also waits for a running expire() (Linux del_timer_sync), never call it from expire(). */
void timer_event_cancel(timer_event_t *timer);
/* A CPU goes offline: its armed timers move to target_cpu with their deadlines; target_cpu must reprogram (a reschedule). */
void timer_migrate_cpu(uint32_t source_cpu, uint32_t target_cpu);
/* Program the calling CPU's timer for its earliest event or scheduler_deadline (0 = none); interrupts off. Returns the deadline set. */
uint64_t timer_program_current_cpu(uint64_t scheduler_deadline);
