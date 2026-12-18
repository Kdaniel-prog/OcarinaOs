/* kernel/sched/timer.c — per-CPU timer queues: an AVL tree ordered by deadline, one one-shot interrupt per earliest event. */
#include "timer.h"
#include "sched.h"
#include "hal/cpu/interrupts/idt.h"
#include "hal/cpu/smp/per_cpu.h"
#include "hal/cpu/spinlock.h"
#include "hal/platform/time/system_timer.h"
#include <stddef.h>

typedef struct {
    spinlock_t      lock;
    balanced_tree_t events;
    uint64_t        scheduler_deadline;   // last value passed to timer_program_current_cpu
} timer_queue_t;

static timer_queue_t timer_queues[SMP_MAXIMUM_CPUS];

static timer_event_t *timer_of(balanced_tree_node_t *node) {
    return BALANCED_TREE_ENTRY(node, timer_event_t, node);
}

static int timer_less(const balanced_tree_node_t *first, const balanced_tree_node_t *second) {
    const timer_event_t *first_timer = BALANCED_TREE_ENTRY(first, timer_event_t, node);
    const timer_event_t *second_timer = BALANCED_TREE_ENTRY(second, timer_event_t, node);
    if (first_timer->deadline != second_timer->deadline) return first_timer->deadline < second_timer->deadline;
    return first_timer < second_timer;
}

static uint64_t earliest_deadline(timer_queue_t *queue) {
    spinlock_acquire(&queue->lock);
    balanced_tree_node_t *first = balanced_tree_first(&queue->events);
    uint64_t deadline = first ? timer_of(first)->deadline : 0;
    spinlock_release(&queue->lock);
    return deadline;
}

uint64_t timer_program_current_cpu(uint64_t scheduler_deadline) {
    timer_queue_t *queue = &timer_queues[per_cpu_current()->index];
    queue->scheduler_deadline = scheduler_deadline;
    uint64_t deadline = earliest_deadline(queue);
    if (!deadline || (scheduler_deadline && scheduler_deadline < deadline)) deadline = scheduler_deadline;
    system_timer_set_event(deadline);
    return deadline;
}

/* Pops one expired timer at a time, so a callback can arm timers on this queue again. */
static void run_expired_timers(timer_queue_t *queue, uint64_t now) {
    for (;;) {
        spinlock_acquire(&queue->lock);
        balanced_tree_node_t *first = balanced_tree_first(&queue->events);
        timer_event_t *timer = first ? timer_of(first) : NULL;
        if (!timer || timer->deadline > now) {
            spinlock_release(&queue->lock);
            return;
        }
        balanced_tree_remove(&queue->events, first);
        timer->queue_cpu = TIMER_EVENT_NOT_ARMED;
        timer->running = 1;
        spinlock_release(&queue->lock);
        timer->expire(timer);
        __atomic_store_n(&timer->running, 0, __ATOMIC_RELEASE);   // last access: a canceller may free the timer now
    }
}

static void timer_interrupt(void *context) {
    (void)context;
    uint64_t now = system_timer_nanoseconds();
    system_timer_update_ticks(now);
    run_expired_timers(&timer_queues[per_cpu_current()->index], now);
    timer_program_current_cpu(sched_timer_tick(now));
}

void timer_event_initialize(timer_event_t *timer, void (*expire)(timer_event_t *timer)) {
    timer->expire = expire;
    timer->queue_cpu = TIMER_EVENT_NOT_ARMED;
    timer->running = 0;
}

/* Takes the timer out of its queue; a callback that already started keeps running. */
static void timer_event_dequeue(timer_event_t *timer) {
    uint64_t flags = interrupts_save_and_disable();
    for (;;) {
        int32_t cpu = timer->queue_cpu;
        if (cpu == TIMER_EVENT_NOT_ARMED) break;
        timer_queue_t *queue = &timer_queues[cpu];
        spinlock_acquire(&queue->lock);
        int still_queued = timer->queue_cpu == cpu;
        if (still_queued) {
            balanced_tree_remove(&queue->events, &timer->node);
            timer->queue_cpu = TIMER_EVENT_NOT_ARMED;
        }
        spinlock_release(&queue->lock);
        if (still_queued) break;
    }
    interrupts_restore(flags);
}

/* The wait is bounded by one callback, which runs with interrupts off and takes no sleeping lock. */
void timer_event_cancel(timer_event_t *timer) {
    do {
        timer_event_dequeue(timer);
        while (__atomic_load_n(&timer->running, __ATOMIC_ACQUIRE)) __asm__ volatile("pause");
    } while (timer->queue_cpu != TIMER_EVENT_NOT_ARMED);
}

void timer_event_arm(timer_event_t *timer, uint64_t deadline) {
    uint64_t flags = interrupts_save_and_disable();
    timer_event_dequeue(timer);
    uint32_t cpu = per_cpu_current()->index;
    timer_queue_t *queue = &timer_queues[cpu];
    spinlock_acquire(&queue->lock);
    timer->deadline = deadline;
    timer->queue_cpu = (int32_t)cpu;
    balanced_tree_insert(&queue->events, &timer->node);
    int earliest = balanced_tree_first(&queue->events) == &timer->node;
    spinlock_release(&queue->lock);
    if (earliest) timer_program_current_cpu(queue->scheduler_deadline);
    interrupts_restore(flags);
}

/* Both queues locked, in address order like the run queues, so no cancel sees the timer between them. */
void timer_migrate_cpu(uint32_t source_cpu, uint32_t target_cpu) {
    timer_queue_t *source = &timer_queues[source_cpu], *target = &timer_queues[target_cpu];
    timer_queue_t *first = source < target ? source : target, *second = source < target ? target : source;
    uint64_t flags = interrupts_save_and_disable();
    spinlock_acquire(&first->lock);
    spinlock_acquire(&second->lock);
    for (balanced_tree_node_t *node; (node = balanced_tree_first(&source->events));) {
        balanced_tree_remove(&source->events, node);
        timer_of(node)->queue_cpu = (int32_t)target_cpu;
        balanced_tree_insert(&target->events, node);
    }
    spinlock_release(&second->lock);
    spinlock_release(&first->lock);
    interrupts_restore(flags);
}

void timer_initialize(void) {
    for (int cpu = 0; cpu < SMP_MAXIMUM_CPUS; cpu++) {
        timer_queues[cpu].lock = (spinlock_t)SPINLOCK_INITIALIZER;
        timer_queues[cpu].events = (balanced_tree_t){ .root = NULL, .less = timer_less, .update = NULL };
    }
    idt_register_handler(IDT_VECTOR_LOCAL_APIC_TIMER, timer_interrupt, NULL);
}
