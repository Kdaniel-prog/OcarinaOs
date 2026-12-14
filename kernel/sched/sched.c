/* kernel/sched/sched.c — per-CPU EEVDF run queues, wake-ups, work stealing, wait queues and idle; see docs/scheduler.md. */
#include "sched.h"
#include "kernel_lock.h"
#include "timer.h"
#include "utilization.h"
#include "platform/serial.h"
#include "platform/system_timer.h"
#include "cpu/per_cpu.h"
#include "cpu/gdt.h"
#include "cpu/idt.h"
#include "cpu/local_apic.h"
#include "cpu/msr.h"
#include "cpu/cpu_idle.h"
#include "../../kernel/mm/vmm.h"
#include <stddef.h>

#define NICE_0_WEIGHT                  1024
#define NICE_LEVELS                    40
#define BASE_SLICE_NANOSECONDS         3000000ULL    /* Linux EEVDF default on 4-8 CPUs */
#define HOUSEKEEPING_TICK_NANOSECONDS  SYSTEM_TIMER_NANOSECONDS_PER_TICK
#define LAG_LIMIT_SLICES               2
#define ALL_CPUS                       (~0ULL)
#define NO_CPU                         SMP_MAXIMUM_CPUS
#define INITIAL_RFLAGS                 0x2           /* reserved bit 1; interrupts stay off until sched_thread_start */
#define SELF_TEST_SWITCHES             3
#define GROUP_WEIGHT_MAXIMUM           (88761ULL * 100)   /* nice -20 in a group of cpu.weight 10000 */
#define DEFAULT_PERIOD_NANOSECONDS     100000000ULL       /* cpu.max default period, 100 ms */

/* Linux sched_prio_to_weight: each nice step changes the CPU share by about 10 %. */
static const uint32_t nice_to_weight[NICE_LEVELS] = {
    88761, 71755, 56483, 46273, 36291, 29154, 23254, 18705, 14949, 11916,
     9548,  7620,  6100,  4904,  3906,  3121,  2501,  1991,  1586,  1277,
     1024,   820,   655,   526,   423,   335,   272,   215,   172,   137,
      110,    87,    70,    56,    45,    36,    29,    23,    18,    15,
};

typedef struct {
    spinlock_t      lock;
    balanced_tree_t ready;               // runnable threads except current, ordered by virtual deadline
    uint32_t        ready_count;
    uint64_t        total_weight;        // ready threads + current when it is runnable
    int64_t         weighted_vruntime;   // sum of weight * (vruntime - zero_vruntime) over the same threads
    int64_t         zero_vruntime;       // reference point that keeps the sum small
    thread_t       *current;
    thread_t       *idle_thread;
    thread_t       *previous;            // thread switched away from, finished by the incoming one
    uint64_t        next_tick;           // housekeeping tick while busy
    uint64_t        slice_end;           // monotonic time at which current's slice runs out
    volatile uint32_t in_idle_loop;      // this CPU has reached sched_idle
    utilization_t   utilization;         // busy share of this CPU, input of the frequency governor
} run_queue_t;

static run_queue_t run_queues[SMP_MAXIMUM_CPUS];
static thread_t    idle_threads[SMP_MAXIMUM_CPUS];   // each CPU's boot context
static process_t   idle_process;
static volatile uint64_t scheduler_cpu_mask;          // CPUs that run threads
static thread_t *finished_threads;                    // dead threads that have left every CPU, for the reaper
static void (*thread_finished_hook)(void);
static int  (*user_return_pending)(thread_t *thread);
static void (*user_return_work)(trap_frame_t *frame);
static void (*utilization_hook)(uint32_t cpu, uint32_t utilization, uint64_t now);

extern void thread_entry_trampoline(void);

static thread_t *thread_of(const balanced_tree_node_t *node) {
    return BALANCED_TREE_ENTRY(node, thread_t, run_queue_node);
}

static run_queue_t *current_run_queue(void) {
    return &run_queues[per_cpu_current()->index];
}

static int is_idle_thread(const thread_t *thread) {
    return thread->process == &idle_process;
}

// ── Virtual time (EEVDF) ──────────────────────────────────────────────────────

static int64_t virtual_from_real(uint64_t nanoseconds, uint32_t weight) {
    return (int64_t)(nanoseconds * NICE_0_WEIGHT / weight);
}

static uint64_t real_from_virtual(int64_t virtual_nanoseconds, uint32_t weight) {
    return virtual_nanoseconds > 0 ? (uint64_t)virtual_nanoseconds * weight / NICE_0_WEIGHT : 0;
}

static int64_t virtual_slice(const thread_t *thread) {
    return virtual_from_real(BASE_SLICE_NANOSECONDS, thread->weight);
}

static int deadline_less(const balanced_tree_node_t *first, const balanced_tree_node_t *second) {
    const thread_t *first_thread = thread_of(first), *second_thread = thread_of(second);
    if (first_thread->virtual_deadline != second_thread->virtual_deadline)
        return first_thread->virtual_deadline < second_thread->virtual_deadline;
    return first_thread < second_thread;
}

static void update_subtree_minimum(balanced_tree_node_t *node) {
    thread_t *thread = thread_of(node);
    int64_t minimum = thread->vruntime;
    if (node->left && thread_of(node->left)->subtree_minimum_vruntime < minimum) minimum = thread_of(node->left)->subtree_minimum_vruntime;
    if (node->right && thread_of(node->right)->subtree_minimum_vruntime < minimum) minimum = thread_of(node->right)->subtree_minimum_vruntime;
    thread->subtree_minimum_vruntime = minimum;
}

/* Eligible means lag >= 0: vruntime <= the weighted average V, compared without a division. */
static int vruntime_eligible(const run_queue_t *queue, int64_t vruntime) {
    return (vruntime - queue->zero_vruntime) * (int64_t)queue->total_weight <= queue->weighted_vruntime;
}

static int64_t average_vruntime(const run_queue_t *queue) {
    if (!queue->total_weight) return queue->zero_vruntime;
    return queue->zero_vruntime + queue->weighted_vruntime / (int64_t)queue->total_weight;
}

static void account_add(run_queue_t *queue, const thread_t *thread) {
    queue->total_weight += thread->weight;
    queue->weighted_vruntime += (int64_t)thread->weight * (thread->vruntime - queue->zero_vruntime);
}

static void account_remove(run_queue_t *queue, const thread_t *thread) {
    queue->total_weight -= thread->weight;
    queue->weighted_vruntime -= (int64_t)thread->weight * (thread->vruntime - queue->zero_vruntime);
}

static void move_zero_vruntime(run_queue_t *queue) {
    int64_t minimum = queue->zero_vruntime;
    int found = 0;
    thread_t *current = queue->current;
    if (current != queue->idle_thread && current->state == THREAD_RUNNING) { minimum = current->vruntime; found = 1; }
    if (queue->ready.root) {
        int64_t tree_minimum = thread_of(queue->ready.root)->subtree_minimum_vruntime;
        if (!found || tree_minimum < minimum) minimum = tree_minimum;
        found = 1;
    }
    if (!found) return;
    queue->weighted_vruntime -= (minimum - queue->zero_vruntime) * (int64_t)queue->total_weight;
    queue->zero_vruntime = minimum;
}

/* Lag is kept across sleeps and migrations, clamped so a long sleeper gets no burst of extra CPU. */
static void save_lag(const run_queue_t *queue, thread_t *thread) {
    int64_t limit = LAG_LIMIT_SLICES * virtual_slice(thread);
    int64_t lag = average_vruntime(queue) - thread->vruntime;
    thread->lag = lag > limit ? limit : (lag < -limit ? -limit : lag);
}

static void ready_insert(run_queue_t *queue, thread_t *thread) {
    thread->queued = 1;
    balanced_tree_insert(&queue->ready, &thread->run_queue_node);
    queue->ready_count++;
}

static void ready_remove(run_queue_t *queue, thread_t *thread) {
    balanced_tree_remove(&queue->ready, &thread->run_queue_node);
    thread->queued = 0;
    queue->ready_count--;
}

/* Thread joins the queue: vruntime from its saved lag, a fresh virtual deadline one slice ahead. */
static void enqueue(run_queue_t *queue, thread_t *thread) {
    thread->vruntime = average_vruntime(queue) - thread->lag;
    thread->virtual_deadline = thread->vruntime + virtual_slice(thread);
    thread->state = THREAD_READY;
    account_add(queue, thread);
    ready_insert(queue, thread);
}

static void leave_queue_accounting(run_queue_t *queue, thread_t *thread) {
    save_lag(queue, thread);
    account_remove(queue, thread);
}

/* The nice weight scaled by the weight of every enclosing group (a flat approximation of Linux group entities). */
static uint32_t thread_weight(const thread_t *thread) {
    uint64_t weight = nice_to_weight[thread->nice - SCHED_NICE_MINIMUM];
    for (const sched_group_t *group = thread->group; group; group = group->parent)
        if (group->weight != NICE_0_WEIGHT) weight = weight * group->weight / NICE_0_WEIGHT;
    if (weight < 1) return 1;
    return weight > GROUP_WEIGHT_MAXIMUM ? (uint32_t)GROUP_WEIGHT_MAXIMUM : (uint32_t)weight;
}

/* cpu.max: a group past its quota throttles the thread until the period ends (scheduler_return_to_user). */
static void group_charge_bandwidth(sched_group_t *group, thread_t *thread, uint64_t delta, uint64_t now) {
    spinlock_acquire(&group->lock);
    if (group->quota_nanoseconds) {
        if (now >= group->period_end) {
            group->period_end = now + group->period_nanoseconds;
            group->period_usage = 0;
            group->throttled_in_period = 0;
            group->periods++;
        }
        group->period_usage += delta;
        if (group->period_usage >= group->quota_nanoseconds) {
            if (!group->throttled_in_period) {
                group->throttled_in_period = 1;
                group->throttled_periods++;
                group->throttled_nanoseconds += group->period_end - now;
            }
            if (group->period_end > thread->throttle_deadline) thread->throttle_deadline = group->period_end;
        }
    }
    spinlock_release(&group->lock);
}

static void group_charge(thread_t *thread, uint64_t delta, uint64_t now) {
    for (sched_group_t *group = thread->group; group; group = group->parent) {
        __atomic_fetch_add(&group->usage_nanoseconds, delta, __ATOMIC_RELAXED);
        if (__atomic_load_n(&group->quota_nanoseconds, __ATOMIC_RELAXED)) group_charge_bandwidth(group, thread, delta, now);
    }
}

/* Charges the running thread; returns 1 when its slice ran out (it then gets the next virtual deadline). */
static int account_current(run_queue_t *queue, uint64_t now) {
    thread_t *current = queue->current;
    if (current == queue->idle_thread || now <= current->execution_start) return 0;
    uint64_t delta = now - current->execution_start;
    current->execution_start = now;
    current->runtime_nanoseconds += delta;
    if (current->group) group_charge(current, delta, now);
    int64_t virtual_delta = virtual_from_real(delta, current->weight);
    current->vruntime += virtual_delta;
    queue->weighted_vruntime += (int64_t)current->weight * virtual_delta;
    if (current->vruntime < current->virtual_deadline) return 0;
    current->virtual_deadline = current->vruntime + virtual_slice(current);
    return 1;
}

/* Earliest virtual deadline among eligible threads, O(log n) through the subtree minimum vruntime. */
static thread_t *pick_eligible(const run_queue_t *queue) {
    balanced_tree_node_t *node = queue->ready.root;
    while (node) {
        if (node->left && vruntime_eligible(queue, thread_of(node->left)->subtree_minimum_vruntime)) { node = node->left; continue; }
        if (vruntime_eligible(queue, thread_of(node)->vruntime)) return thread_of(node);
        node = node->right;
        if (node && !vruntime_eligible(queue, thread_of(node)->subtree_minimum_vruntime)) break;
    }
    balanced_tree_node_t *first = balanced_tree_first(&queue->ready);
    return first ? thread_of(first) : NULL;
}

// ── CPU selection, IPIs, work stealing ────────────────────────────────────────

static void run_queue_lock_pair(run_queue_t *first, run_queue_t *second) {
    if (first == second) { spinlock_acquire(&first->lock); return; }
    if (first < second) { spinlock_acquire(&first->lock); spinlock_acquire(&second->lock); return; }
    spinlock_acquire(&second->lock);
    spinlock_acquire(&first->lock);
}

static void run_queue_unlock_pair(run_queue_t *first, run_queue_t *second) {
    spinlock_release(&first->lock);
    if (first != second) spinlock_release(&second->lock);
}

static int cpu_available(uint32_t cpu) {
    const run_queue_t *queue = &run_queues[cpu];
    return queue->in_idle_loop && queue->current == queue->idle_thread && !queue->ready_count;
}

static uint64_t allowed_cpus(const thread_t *thread) {
    uint64_t allowed = thread->affinity_mask & scheduler_cpu_mask;
    return allowed ? allowed : scheduler_cpu_mask;
}

static uint32_t cpu_load(uint32_t cpu) {
    return run_queues[cpu].ready_count + (run_queues[cpu].current != run_queues[cpu].idle_thread);
}

uint32_t sched_busy_threads(void) {
    uint32_t busy = 0;
    for (uint32_t cpu = 0; cpu < SMP_MAXIMUM_CPUS; cpu++)
        if (scheduler_cpu_mask & (1ULL << cpu)) busy += cpu_load(cpu);
    return busy;
}

/* Prefer the last CPU when it is idle, then any idle allowed CPU, then the allowed CPU with the fewest ready threads. */
static uint32_t select_cpu(const thread_t *thread, uint32_t previous_cpu) {
    uint64_t allowed = allowed_cpus(thread);
    if ((allowed & (1ULL << previous_cpu)) && cpu_available(previous_cpu)) return previous_cpu;
    uint32_t best = NO_CPU, best_load = 0;
    for (uint32_t cpu = 0; cpu < SMP_MAXIMUM_CPUS; cpu++) {
        if (!(allowed & (1ULL << cpu))) continue;
        if (cpu_available(cpu)) return cpu;
        uint32_t load = cpu_load(cpu);
        if (best == NO_CPU || load < best_load || (load == best_load && cpu == previous_cpu)) { best = cpu; best_load = load; }
    }
    return best;
}

static void request_reschedule(uint32_t cpu_index) {
    per_cpu_t *cpu = &per_cpu_blocks[cpu_index];
    if (cpu == per_cpu_current()) { cpu->reschedule_requested = 1; return; }
    if (__atomic_exchange_n(&cpu->reschedule_requested, 1, __ATOMIC_SEQ_CST)) return;
    local_apic_send_ipi(cpu->local_apic_id, IDT_VECTOR_RESCHEDULE);
}

void sched_request_reschedule(uint32_t cpu) { request_reschedule(cpu); }

/* Scheduler event on queue's CPU (queue lock held): account the last span and tell the frequency governor. */
static void utilization_event(run_queue_t *queue, uint32_t cpu, uint64_t now, int busy) {
    utilization_update(&queue->utilization, now, busy);
    void (*hook)(uint32_t, uint32_t, uint64_t) = __atomic_load_n(&utilization_hook, __ATOMIC_ACQUIRE);
    if (hook) hook(cpu, queue->utilization.average, now);
}

void sched_set_utilization_hook(void (*hook)(uint32_t cpu, uint32_t utilization, uint64_t now)) {
    __atomic_store_n(&utilization_hook, hook, __ATOMIC_RELEASE);
}

/* Wake-up preemption: an eligible thread with an earlier virtual deadline takes the CPU (low latency for interactive threads). */
static void check_preempt(const run_queue_t *queue, const thread_t *woken, uint32_t cpu) {
    const thread_t *current = queue->current;
    if (current == queue->idle_thread ||
        (vruntime_eligible(queue, woken->vruntime) && woken->virtual_deadline < current->virtual_deadline))
        request_reschedule(cpu);
}

/* Queue a runnable thread that is in no run queue (new, or moved off a CPU it may not use). */
static void place_thread(thread_t *thread) {
    uint32_t cpu = select_cpu(thread, thread->cpu);
    run_queue_t *queue = &run_queues[cpu];
    uint64_t flags = spinlock_acquire_save(&queue->lock);
    thread->cpu = cpu;
    enqueue(queue, thread);
    check_preempt(queue, thread, cpu);
    spinlock_release_restore(&queue->lock, flags);
}

/* In-order search: the first ready thread that may run on cpu. */
static thread_t *find_movable(balanced_tree_node_t *node, uint64_t cpu_bit) {
    if (!node) return NULL;
    thread_t *found = find_movable(node->left, cpu_bit);
    if (found) return found;
    if (thread_of(node)->affinity_mask & cpu_bit) return thread_of(node);
    return find_movable(node->right, cpu_bit);
}

/* An idle CPU takes one ready thread from the busiest run queue; returns 1 if it got one. */
static int steal_thread(uint32_t thief) {
    uint32_t victim = NO_CPU, most_ready = 0;
    for (uint32_t cpu = 0; cpu < SMP_MAXIMUM_CPUS; cpu++) {
        if (cpu == thief || !(scheduler_cpu_mask & (1ULL << cpu))) continue;
        if (run_queues[cpu].ready_count > most_ready) { most_ready = run_queues[cpu].ready_count; victim = cpu; }
    }
    if (victim == NO_CPU) return 0;
    run_queue_t *own = &run_queues[thief], *busiest = &run_queues[victim];
    run_queue_lock_pair(own, busiest);
    thread_t *stolen = find_movable(busiest->ready.root, 1ULL << thief);
    if (stolen) {
        ready_remove(busiest, stolen);
        leave_queue_accounting(busiest, stolen);
        stolen->cpu = thief;
        enqueue(own, stolen);
    }
    run_queue_unlock_pair(own, busiest);
    return stolen != NULL;
}

/* A busy CPU with waiting threads wakes one idle CPU, which then steals. */
static void kick_idle_cpu(void) {
    for (uint32_t cpu = 0; cpu < SMP_MAXIMUM_CPUS; cpu++) {
        if (!(scheduler_cpu_mask & (1ULL << cpu)) || !per_cpu_blocks[cpu].idle) continue;
        request_reschedule(cpu);
        return;
    }
}

// ── Switching ─────────────────────────────────────────────────────────────────

thread_t *sched_current(void) { return per_cpu_current()->current_thread; }

uint32_t sched_current_cpu(void) { return per_cpu_current()->index; }

uint64_t sched_online_cpu_mask(void) { return scheduler_cpu_mask; }

uint64_t sched_thread_runtime(const thread_t *thread) {
    uint64_t runtime = thread->runtime_nanoseconds;
    if (thread == sched_current()) runtime += system_timer_nanoseconds() - thread->execution_start;
    return runtime;
}

thread_t *sched_take_finished_threads(void) {
    return __atomic_exchange_n(&finished_threads, NULL, __ATOMIC_ACQUIRE);
}

void sched_set_thread_finished_hook(void (*hook)(void)) {
    __atomic_store_n(&thread_finished_hook, hook, __ATOMIC_RELEASE);
}

/* Lock-free push; the reaper takes the whole list at once, so there is no ABA problem. */
static void thread_finished(thread_t *thread) {
    thread_t *head = __atomic_load_n(&finished_threads, __ATOMIC_RELAXED);
    do thread->finished_next = head;
    while (!__atomic_compare_exchange_n(&finished_threads, &head, thread, 1, __ATOMIC_RELEASE, __ATOMIC_RELAXED));
    void (*hook)(void) = __atomic_load_n(&thread_finished_hook, __ATOMIC_ACQUIRE);
    if (hook) hook();
}

static uint64_t scheduler_deadline(run_queue_t *queue, uint64_t now) {
    // kmain's boot code runs as the idle thread before sched_idle(); it still needs tick_count to advance.
    if (queue->current == queue->idle_thread && queue->in_idle_loop) return 0;
    if (now >= queue->next_tick) queue->next_tick = now + HOUSEKEEPING_TICK_NANOSECONDS;
    uint64_t deadline = queue->next_tick;
    if (queue->ready_count && queue->slice_end > now && queue->slice_end < deadline) deadline = queue->slice_end;
    return deadline;
}

/* The outgoing thread goes back to the tree, leaves the CPU (blocked, dead) or is moved after the switch. */
static void put_previous(run_queue_t *queue, thread_t *previous, uint32_t cpu, uint64_t now) {
    account_current(queue, now);
    if (previous->state == THREAD_BLOCKED && previous->wakeup_pending) {
        previous->wakeup_pending = 0;
        previous->state = THREAD_RUNNING;
    }
    if (previous->state != THREAD_RUNNING) {
        leave_queue_accounting(queue, previous);
        return;
    }
    previous->state = THREAD_READY;
    if (previous->affinity_mask & (1ULL << cpu)) {
        ready_insert(queue, previous);
        return;
    }
    leave_queue_accounting(queue, previous);
    previous->migrate_after_switch = 1;
}

/* Runs on the incoming thread after context_switch, holding the outgoing one's run queue lock; a dead outgoing thread goes to the reaper (Linux finish_task_switch). */
static void finish_switch(run_queue_t *queue) {
    thread_t *previous = queue->previous;
    int migrate = previous->migrate_after_switch;
    int dead = previous->state == THREAD_DEAD;
    previous->migrate_after_switch = 0;
    __atomic_store_n(&previous->on_cpu, 0, __ATOMIC_RELEASE);
    spinlock_release(&queue->lock);
    if (migrate) place_thread(previous);
    if (dead) thread_finished(previous);
}

static void switch_to(run_queue_t *queue, per_cpu_t *cpu, thread_t *previous, thread_t *next, uint64_t now) {
    queue->previous = previous;
    queue->current = next;
    cpu->current_thread = next;
    next->state = THREAD_RUNNING;
    next->on_cpu = 1;
    next->cpu = cpu->index;
    next->execution_start = now;
    queue->slice_end = now + real_from_virtual(next->virtual_deadline - next->vruntime, next->weight);
    // Syscall entry and ring-3 interrupts must land on the incoming thread's kernel stack.
    if (next->kernel_stack) {
        cpu->kernel_rsp = (uint64_t)next->kernel_stack;
        gdt_set_tss_rsp0(cpu->index, (uint64_t)next->kernel_stack);
    }
    // The kernel never touches SSE, so the live FPU registers belong to the previous thread's user code.
    __asm__ volatile ("fxsave (%0)" :: "r"(previous->fpu_state) : "memory");
    __asm__ volatile ("fxrstor (%0)" :: "r"(next->fpu_state) : "memory");
    msr_write(MSR_FS_BASE, next->fs_base);
    uint64_t pagemap = (uint64_t)next->process->pagemap;
    __atomic_store_n(&cpu->active_pagemap, pagemap, __ATOMIC_SEQ_CST);
    timer_program_current_cpu(scheduler_deadline(queue, now));
    context_switch(&previous->saved_stack_pointer, next->saved_stack_pointer, pagemap);
    finish_switch(current_run_queue());
}

/* Interrupts off, no lock held. The kernel lock is dropped while the thread is switched out. */
static void schedule(void) {
    thread_t *previous = sched_current();
    uint32_t kernel_lock_depth = kernel_lock_release_for_switch(previous);
    per_cpu_t *cpu = per_cpu_current();
    run_queue_t *queue = &run_queues[cpu->index];
    spinlock_acquire(&queue->lock);
    cpu->reschedule_requested = 0;
    uint64_t now = system_timer_nanoseconds();
    system_timer_update_ticks(now);
    utilization_event(queue, cpu->index, now, previous != queue->idle_thread);
    if (previous != queue->idle_thread) put_previous(queue, previous, cpu->index, now);
    thread_t *next = pick_eligible(queue);
    if (next) ready_remove(queue, next);
    else next = queue->idle_thread;
    move_zero_vruntime(queue);
    if (next == previous) {
        previous->state = THREAD_RUNNING;
        queue->slice_end = now + real_from_virtual(previous->virtual_deadline - previous->vruntime, previous->weight);
        timer_program_current_cpu(scheduler_deadline(queue, now));
        spinlock_release(&queue->lock);
    } else {
        switch_to(queue, cpu, previous, next, now);
    }
    kernel_lock_reacquire(previous, kernel_lock_depth);
}

/* First code of every new thread (called from thread_entry_trampoline): finish the switch, take the kernel lock. */
void sched_thread_start(void) {
    finish_switch(current_run_queue());
    kernel_lock_reacquire(sched_current(), 1);
    __asm__ volatile("sti");
}

void sched_prepare_thread_context(thread_t *thread, uint8_t *stack_top, void (*entry)(void)) {
    uint64_t *stack = (uint64_t *)stack_top;
    *--stack = (uint64_t)thread_entry_trampoline;   // return address of context_switch
    *--stack = INITIAL_RFLAGS;
    *--stack = (uint64_t)entry;                      // rbx
    for (int register_index = 0; register_index < 5; register_index++) *--stack = 0;   // rbp, r12-r15
    thread->saved_stack_pointer = (uint64_t)stack;
}

static void sleep_timer_expired(timer_event_t *timer) {
    sched_wake(BALANCED_TREE_ENTRY(timer, thread_t, sleep_timer));
}

void sched_initialize_thread(thread_t *thread) {
    thread_t *parent = sched_current();
    int inherit = parent && !is_idle_thread(parent);
    thread->nice = inherit ? parent->nice : 0;
    thread->group = NULL;   /* a personality puts its threads into their group (cgroup_thread_attach) */
    thread->weight = thread_weight(thread);
    thread->affinity_mask = inherit ? parent->affinity_mask : ALL_CPUS;
    thread->cpu = parent ? parent->cpu : 0;
    timer_event_initialize(&thread->sleep_timer, sleep_timer_expired);
}

void sched_add_thread(thread_t *thread) {
    thread->lag = 0;
    place_thread(thread);
}

void sched_yield(void) {
    uint64_t flags = interrupts_save_and_disable();
    run_queue_t *queue = current_run_queue();
    spinlock_acquire(&queue->lock);
    thread_t *current = queue->current;
    if (current != queue->idle_thread) {
        account_current(queue, system_timer_nanoseconds());
        current->virtual_deadline = current->vruntime + virtual_slice(current);
    }
    spinlock_release(&queue->lock);
    schedule();
    interrupts_restore(flags);
}

/* The idle context cannot block: it waits for an interrupt (a wake-up sends a reschedule IPI). */
static void idle_thread_wait(thread_t *idle, uint64_t deadline) {
    if (deadline) timer_event_arm(&idle->sleep_timer, deadline);
    if (!idle->wakeup_pending) __asm__ volatile("sti; hlt; cli");
    idle->wakeup_pending = 0;
    if (deadline) timer_event_cancel(&idle->sleep_timer);
}

void sched_block_current(uint64_t deadline) {
    uint64_t flags = interrupts_save_and_disable();
    thread_t *thread = sched_current();
    if (is_idle_thread(thread)) {
        idle_thread_wait(thread, deadline);
    } else {
        if (deadline) timer_event_arm(&thread->sleep_timer, deadline);
        thread->state = THREAD_BLOCKED;
        schedule();
        if (deadline) timer_event_cancel(&thread->sleep_timer);
    }
    interrupts_restore(flags);
}

/* The permit (wakeup_pending) closes the race with a thread that is still on its way into schedule(). */
void sched_wake(thread_t *thread) {
    __atomic_store_n(&thread->wakeup_pending, 1, __ATOMIC_SEQ_CST);
    uint64_t flags = interrupts_save_and_disable();
    if (is_idle_thread(thread)) {
        request_reschedule(thread->cpu);
        interrupts_restore(flags);
        return;
    }
    for (;;) {
        uint32_t source_cpu = thread->cpu;
        uint32_t target_cpu = select_cpu(thread, source_cpu);
        run_queue_t *source = &run_queues[source_cpu], *target = &run_queues[target_cpu];
        run_queue_lock_pair(source, target);
        if (thread->cpu != source_cpu) { run_queue_unlock_pair(source, target); continue; }
        if (thread->state == THREAD_BLOCKED && !thread->on_cpu) {
            thread->wakeup_pending = 0;
            thread->cpu = target_cpu;
            enqueue(target, thread);
            check_preempt(target, thread, target_cpu);
        }
        run_queue_unlock_pair(source, target);
        break;
    }
    interrupts_restore(flags);
}

// ── Affinity and nice ─────────────────────────────────────────────────────────

/* Locks the run queue the thread belongs to; thread->cpu only changes under that lock. */
static run_queue_t *lock_thread_run_queue(const thread_t *thread) {
    for (;;) {
        uint32_t cpu = thread->cpu;
        run_queue_t *queue = &run_queues[cpu];
        spinlock_acquire(&queue->lock);
        if (thread->cpu == cpu) return queue;
        spinlock_release(&queue->lock);
    }
}

int sched_set_affinity(thread_t *thread, uint64_t mask) {
    if (!(mask & scheduler_cpu_mask)) return -1;
    uint64_t flags = interrupts_save_and_disable();
    run_queue_t *queue = lock_thread_run_queue(thread);
    thread->affinity_mask = mask;
    uint64_t cpu_bit = 1ULL << thread->cpu;
    int move = thread->queued && !(mask & cpu_bit);
    if (move) {
        ready_remove(queue, thread);
        leave_queue_accounting(queue, thread);
    } else if (queue->current == thread && !(mask & cpu_bit)) {
        request_reschedule(thread->cpu);
    }
    spinlock_release(&queue->lock);
    if (move) place_thread(thread);
    interrupts_restore(flags);
    return 0;
}

static int nice_clamp(int nice) {
    if (nice < SCHED_NICE_MINIMUM) return SCHED_NICE_MINIMUM;
    return nice > SCHED_NICE_MAXIMUM ? SCHED_NICE_MAXIMUM : nice;
}

uint32_t sched_nice_weight(int nice) { return nice_to_weight[nice_clamp(nice) - SCHED_NICE_MINIMUM]; }

/* Re-weighting keeps the virtual lag, as Linux reweight_entity does. */
static void reweight(thread_t *thread, int nice, sched_group_t *group) {
    uint64_t flags = interrupts_save_and_disable();
    run_queue_t *queue = lock_thread_run_queue(thread);
    int accounted = thread->queued || (queue->current == thread && thread->state == THREAD_RUNNING);
    if (thread->queued) ready_remove(queue, thread);
    if (accounted) leave_queue_accounting(queue, thread);
    thread->nice = nice;
    thread->group = group;
    thread->weight = thread_weight(thread);
    if (accounted) {
        thread->vruntime = average_vruntime(queue) - thread->lag;
        thread->virtual_deadline = thread->vruntime + virtual_slice(thread);
        account_add(queue, thread);
    }
    if (thread->state == THREAD_READY && accounted) ready_insert(queue, thread);
    spinlock_release(&queue->lock);
    interrupts_restore(flags);
}

void sched_set_nice(thread_t *thread, int nice) { reweight(thread, nice_clamp(nice), thread->group); }

void sched_set_group(thread_t *thread, sched_group_t *group) { reweight(thread, thread->nice, group); }

void sched_group_initialize(sched_group_t *group, sched_group_t *parent) {
    *group = (sched_group_t){ .parent = parent, .weight = NICE_0_WEIGHT, .period_nanoseconds = DEFAULT_PERIOD_NANOSECONDS,
                              .lock = SPINLOCK_INITIALIZER };
}

void sched_group_set_bandwidth(sched_group_t *group, uint64_t quota_nanoseconds, uint64_t period_nanoseconds) {
    uint64_t flags = interrupts_save_and_disable();
    spinlock_acquire(&group->lock);
    group->period_nanoseconds = period_nanoseconds;
    group->period_end = 0;
    __atomic_store_n(&group->quota_nanoseconds, quota_nanoseconds, __ATOMIC_RELAXED);
    spinlock_release(&group->lock);
    interrupts_restore(flags);
}

// ── Timer tick and the way back to user mode ──────────────────────────────────

uint64_t sched_timer_tick(uint64_t now) {
    per_cpu_t *cpu = per_cpu_current();
    run_queue_t *queue = &run_queues[cpu->index];
    spinlock_acquire(&queue->lock);
    int waiting = queue->ready_count != 0;
    int busy = queue->current != queue->idle_thread;
    if (busy && (account_current(queue, now) || now >= queue->slice_end) && waiting)
        cpu->reschedule_requested = 1;
    if (busy && queue->current->throttle_deadline) cpu->reschedule_requested = 1;
    if (busy) utilization_event(queue, cpu->index, now, 1);
    uint64_t deadline = scheduler_deadline(queue, now);
    spinlock_release(&queue->lock);
    // An idle CPU runs its own woken threads; only a busy one asks an idle CPU to steal.
    if (waiting && busy) kick_idle_cpu();
    return deadline;
}

void sched_set_user_return_hooks(int (*pending)(thread_t *thread), void (*work)(trap_frame_t *frame)) {
    user_return_pending = pending;
    user_return_work = work;
}

/* interrupt_common, after the handler: an interrupt from user mode lets the personality deliver signals. */
void sched_user_interrupt_return(trap_frame_t *frame) {
    thread_t *thread = sched_current();
    if (is_idle_thread(thread) || !user_return_pending || !user_return_pending(thread)) return;
    __asm__ volatile("sti");
    kernel_lock_acquire();
    user_return_work(frame);
    __asm__ volatile("cli");
}

/* Sleeps out a cpu.max throttle; early wake-ups (signals, stale permits) sleep again until the period ends. */
static void throttle_current(thread_t *thread) {
    uint64_t deadline = thread->throttle_deadline;
    thread->throttle_deadline = 0;
    while (system_timer_nanoseconds() < deadline) sched_block_current(deadline);
}

/* trap_return, for every return to ring 3: drop the kernel lock, then take a requested reschedule or throttle. */
void scheduler_return_to_user(void) {
    kernel_lock_release_all();
    __asm__ volatile("cli");
    for (;;) {
        while (per_cpu_current()->reschedule_requested) {
            schedule();
            __asm__ volatile("cli");
        }
        thread_t *current = sched_current();
        if (!current->throttle_deadline) return;
        throttle_current(current);
        __asm__ volatile("cli");
    }
}

// ── Wait queues ───────────────────────────────────────────────────────────────

/* Exclusive waiters go to the tail, the others to the head (Linux add_wait_queue_exclusive / add_wait_queue). */
static void entry_link(wait_queue_t *queue, wait_queue_entry_t *entry) {
    entry->queued = 1;
    if (entry->exclusive) {
        entry->next = NULL;
        entry->previous = queue->tail;
        if (queue->tail) queue->tail->next = entry; else queue->head = entry;
        queue->tail = entry;
        return;
    }
    entry->previous = NULL;
    entry->next = queue->head;
    if (queue->head) queue->head->previous = entry; else queue->tail = entry;
    queue->head = entry;
}

static void entry_unlink(wait_queue_t *queue, wait_queue_entry_t *entry) {
    if (!entry->queued) return;
    if (entry->previous) entry->previous->next = entry->next; else queue->head = entry->next;
    if (entry->next) entry->next->previous = entry->previous; else queue->tail = entry->previous;
    entry->queued = 0;
}

/* The entry lives on the waiter's stack; wakers touch it only under the queue lock, which the waiter takes before it returns. */
static int wait_until(wait_queue_t *queue, wait_queue_entry_t *entry, uint64_t deadline) {
    thread_t *self = sched_current();
    entry->thread = self;
    for (;;) {
        uint64_t flags = spinlock_acquire_save(&queue->lock);
        int satisfied = entry->granted || entry->condition(entry->context);
        if (satisfied || (deadline && system_timer_nanoseconds() >= deadline)) {
            entry_unlink(queue, entry);
            spinlock_release_restore(&queue->lock, flags);
            return satisfied;
        }
        if (is_idle_thread(self)) {
            spinlock_release(&queue->lock);
            idle_thread_wait(self, deadline);
            interrupts_restore(flags);
            continue;
        }
        if (!entry->queued) entry_link(queue, entry);
        self->state = THREAD_BLOCKED;
        spinlock_release(&queue->lock);
        if (deadline) timer_event_arm(&self->sleep_timer, deadline);
        schedule();
        if (deadline) timer_event_cancel(&self->sleep_timer);
        interrupts_restore(flags);
    }
}

int wait_queue_wait_timeout(wait_queue_t *queue, int (*condition)(void *context), void *context, uint64_t deadline_tick) {
    wait_queue_entry_t entry = { .condition = condition, .context = context };
    return wait_until(queue, &entry, deadline_tick * SYSTEM_TIMER_NANOSECONDS_PER_TICK);
}

void wait_queue_wait(wait_queue_t *queue, int (*condition)(void *context), void *context) {
    wait_queue_wait_timeout(queue, condition, context, 0);
}

void wait_queue_wait_exclusive(wait_queue_t *queue, int (*condition)(void *context), void *context) {
    wait_queue_entry_t entry = { .condition = condition, .context = context, .exclusive = 1 };
    wait_until(queue, &entry, 0);
}

void sched_sleep_until(uint64_t deadline_tick) {
    uint64_t deadline = deadline_tick * SYSTEM_TIMER_NANOSECONDS_PER_TICK;
    while (system_timer_nanoseconds() < deadline) sched_block_current(deadline);
}

/* Wakes under the queue lock, so a woken waiter cannot return (and free its entry) while the list is walked. */
void wait_queue_wake_all(wait_queue_t *queue) {
    uint64_t flags = spinlock_acquire_save(&queue->lock);
    while (queue->head) {
        wait_queue_entry_t *entry = queue->head;
        entry_unlink(queue, entry);
        sched_wake(entry->thread);
    }
    spinlock_release_restore(&queue->lock, flags);
}

void wait_queue_hand_off(wait_queue_t *queue, void (*no_waiter)(void *context), void *context) {
    uint64_t flags = spinlock_acquire_save(&queue->lock);
    wait_queue_entry_t *entry = queue->head;
    while (entry && !entry->exclusive) entry = entry->next;
    if (entry) {
        entry_unlink(queue, entry);
        entry->granted = 1;
        sched_wake(entry->thread);
    } else {
        no_waiter(context);
    }
    spinlock_release_restore(&queue->lock, flags);
}

// ── Idle ──────────────────────────────────────────────────────────────────────

/* Makes the calling CPU's boot context its idle thread. */
static void run_queue_prepare_current_cpu(void) {
    per_cpu_t *cpu = per_cpu_current();
    run_queue_t *queue = &run_queues[cpu->index];
    thread_t *idle = &idle_threads[cpu->index];
    idle->state   = THREAD_RUNNING;
    idle->process = &idle_process;
    idle->cpu     = cpu->index;
    idle->on_cpu  = 1;
    timer_event_initialize(&idle->sleep_timer, sleep_timer_expired);
    queue->lock = (spinlock_t)SPINLOCK_INITIALIZER;
    queue->ready = (balanced_tree_t){ .root = NULL, .less = deadline_less, .update = update_subtree_minimum };
    queue->idle_thread = idle;
    queue->current = idle;
    cpu->current_thread = idle;
    cpu->active_pagemap = (uint64_t)kernel_pagemap;
}

void sched_idle(void) {
    __asm__ volatile("cli");
    per_cpu_t *cpu = per_cpu_current();
    if (!run_queues[cpu->index].idle_thread) run_queue_prepare_current_cpu();
    kernel_lock_release_all();
    run_queues[cpu->index].in_idle_loop = 1;
    __atomic_or_fetch(&scheduler_cpu_mask, 1ULL << cpu->index, __ATOMIC_SEQ_CST);
    for (;;) {
        cpu = per_cpu_current();
        run_queue_t *queue = &run_queues[cpu->index];
        if (cpu->reschedule_requested || queue->ready_count || steal_thread(cpu->index)) {
            schedule();
            continue;
        }
        // No periodic tick while idle: only the earliest timer event may wake this CPU.
        cpu->idle = 1;
        uint64_t next_event = timer_program_current_cpu(0);
        if (!cpu->reschedule_requested && !queue->ready_count) cpu_idle_enter(next_event);
        cpu->idle = 0;
        system_timer_update_ticks(system_timer_nanoseconds());
    }
}

// ── Self-test and initialization ────────────────────────────────────────────────────────

static volatile int self_test_interrupts_enabled;
static volatile int self_test_done;

static int interrupts_enabled(void) {
    uint64_t flags;
    __asm__ volatile("pushfq; popq %0" : "=r"(flags));
    return (flags & RFLAGS_INTERRUPT_ENABLE) != 0;
}

/* Blocks with interrupts on; resumed by a thread that switches to it with interrupts off. */
static void self_test_thread_main(void) {
    for (int round = 0; round < SELF_TEST_SWITCHES; round++) {
        sched_block_current(0);
        if (!interrupts_enabled()) self_test_interrupts_enabled = 0;
    }
    self_test_done = 1;
}

void sched_self_test(void) {
    process_t *process = process_create(PERSONALITY_KERNEL);
    thread_t *thread = process ? thread_create(process, self_test_thread_main) : NULL;
    if (!thread) {
        serial_puts("[SCHED] self-test: no memory\n");
        if (process) process_release(process);
        return;
    }
    self_test_interrupts_enabled = 1;
    sched_set_affinity(thread, 1ULL << sched_current_cpu());
    sched_add_thread(thread);
    int kept_own_flag = 1;
    while (!self_test_done) {
        __asm__ volatile("cli");
        sched_wake(thread);
        sched_yield();
        if (interrupts_enabled()) kept_own_flag = 0;
        __asm__ volatile("sti");
    }
    serial_puts(self_test_interrupts_enabled && kept_own_flag
        ? "[SCHED] self-test: interrupt flag kept per thread across context switches\n"
        : "[SCHED] self-test FAILED: interrupt flag leaked across a context switch\n");
}

void sched_init(void) {
    idle_process.pid         = 0;
    idle_process.personality = PERSONALITY_KERNEL;
    idle_process.pagemap     = kernel_pagemap;
    run_queue_prepare_current_cpu();
    scheduler_cpu_mask = 1ULL << per_cpu_current()->index;
    timer_initialize();
    kernel_lock_acquire();
    serial_puts("[SCHED] EEVDF scheduler initialized.\n");
}
