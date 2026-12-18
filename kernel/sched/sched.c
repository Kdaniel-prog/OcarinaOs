/* kernel/sched/sched.c — per-CPU EEVDF run queues, wake-ups, work stealing, wait queues and idle; see docs/kernel/scheduler.md. */
#include "sched.h"
#include "kernel_lock.h"
#include "timer.h"
#include "utilization.h"
#include "hal/platform/serial.h"
#include "hal/platform/time/system_timer.h"
#include "hal/cpu/smp/per_cpu.h"
#include "hal/cpu/gdt.h"
#include "hal/cpu/interrupts/idt.h"
#include "hal/cpu/interrupts/local_apic.h"
#include "hal/cpu/msr.h"
#include "hal/cpu/power/cpu_idle.h"
#include "mm/virtual/vmm.h"
#include "mm/heap/heap.h"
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
#define GROUP_WEIGHT_MINIMUM           2                  /* Linux MIN_SHARES */
#define DEFAULT_PERIOD_NANOSECONDS     100000000ULL       /* cpu.max default period, 100 ms */
#define BOOTSTRAP_CPU                  0
#define OFFLINE_TIMEOUT_TICKS          SYSTEM_TIMER_TICKS_PER_SECOND
#define EINVAL                         22
#define EBUSY                          16

/* Linux sched_prio_to_weight: each nice step changes the CPU share by about 10 %. */
static const uint32_t nice_to_weight[NICE_LEVELS] = {
    88761, 71755, 56483, 46273, 36291, 29154, 23254, 18705, 14949, 11916,
     9548,  7620,  6100,  4904,  3906,  3121,  2501,  1991,  1586,  1277,
     1024,   820,   655,   526,   423,   335,   272,   215,   172,   137,
      110,    87,    70,    56,    45,    36,    29,    23,    18,    15,
};

typedef struct {
    spinlock_t      lock;
    sched_queue_t   root;                // the root group's threads and the other groups' entities
    thread_t       *current;
    thread_t       *idle_thread;
    thread_t       *previous;            // thread switched away from, finished by the incoming one
    uint64_t        next_tick;           // housekeeping tick while busy
    uint64_t        slice_end;           // monotonic time at which current's slice runs out
    volatile uint32_t in_idle_loop;      // this CPU has reached sched_idle
    utilization_t   utilization;         // busy share of this CPU, input of the frequency governor
    uint64_t        busy_nanoseconds;    // time threads ran here (idle excluded), /proc/stat
    uint64_t        user_nanoseconds;    // the part of it spent in user mode, charged at kernel entry (sched_charge_user_time)
    uint64_t        context_switches;    // switches between different threads, idle included
} run_queue_t;

static run_queue_t run_queues[SMP_MAXIMUM_CPUS];
static thread_t    idle_threads[SMP_MAXIMUM_CPUS];   // each CPU's boot context
static process_t   idle_process;
static volatile uint64_t scheduler_cpu_mask;          // CPUs that run threads
static volatile uint64_t offline_requested_mask;      // CPUs asked to leave, cleared by each CPU when it starts leaving
static thread_t *finished_threads;                    // dead threads that have left every CPU, for the reaper
static void (*thread_finished_hook)(void);
static int  (*user_return_pending)(thread_t *thread);
static void (*user_return_work)(trap_frame_t *frame);
static void (*utilization_hook)(uint32_t cpu, uint32_t utilization, uint64_t now);

extern void thread_entry_trampoline(void);

static sched_entity_t *entity_of(const balanced_tree_node_t *node) {
    return BALANCED_TREE_ENTRY(node, sched_entity_t, node);
}

static thread_t *thread_of(const sched_entity_t *entity) {
    return BALANCED_TREE_ENTRY(entity, thread_t, entity);
}

static run_queue_t *current_run_queue(void) {
    return &run_queues[per_cpu_current()->index];
}

static int is_idle_thread(const thread_t *thread) {
    return thread->process == &idle_process;
}

/* Runnable threads on the CPU that are not running (racy reads are fine for the load heuristics). */
static uint32_t waiting_threads(const run_queue_t *queue) {
    const thread_t *current = queue->current;
    uint32_t running = current != queue->idle_thread && current->entity.queued;
    uint32_t count = queue->root.thread_count;
    return count > running ? count - running : 0;
}

// ── Virtual time (EEVDF) ──────────────────────────────────────────────────────

static int64_t virtual_from_real(uint64_t nanoseconds, uint32_t weight) {
    return (int64_t)(nanoseconds * NICE_0_WEIGHT / weight);
}

static uint64_t real_from_virtual(int64_t virtual_nanoseconds, uint32_t weight) {
    return virtual_nanoseconds > 0 ? (uint64_t)virtual_nanoseconds * weight / NICE_0_WEIGHT : 0;
}

static int64_t virtual_slice(const sched_entity_t *entity) {
    return virtual_from_real(BASE_SLICE_NANOSECONDS, entity->weight);
}

static int deadline_less(const balanced_tree_node_t *first, const balanced_tree_node_t *second) {
    const sched_entity_t *first_entity = entity_of(first), *second_entity = entity_of(second);
    if (first_entity->virtual_deadline != second_entity->virtual_deadline)
        return first_entity->virtual_deadline < second_entity->virtual_deadline;
    return first_entity < second_entity;
}

static void update_subtree_minimum(balanced_tree_node_t *node) {
    sched_entity_t *entity = entity_of(node);
    int64_t minimum = entity->vruntime;
    if (node->left && entity_of(node->left)->subtree_minimum_vruntime < minimum) minimum = entity_of(node->left)->subtree_minimum_vruntime;
    if (node->right && entity_of(node->right)->subtree_minimum_vruntime < minimum) minimum = entity_of(node->right)->subtree_minimum_vruntime;
    entity->subtree_minimum_vruntime = minimum;
}

static void queue_initialize(sched_queue_t *queue) {
    *queue = (sched_queue_t){ .ready = { .root = NULL, .less = deadline_less, .update = update_subtree_minimum } };
}

/* Eligible means lag >= 0: vruntime <= the weighted average V, compared without a division. */
static int vruntime_eligible(const sched_queue_t *queue, int64_t vruntime) {
    return (vruntime - queue->zero_vruntime) * (int64_t)queue->total_weight <= queue->weighted_vruntime;
}

static int64_t average_vruntime(const sched_queue_t *queue) {
    if (!queue->total_weight) return queue->zero_vruntime;
    return queue->zero_vruntime + queue->weighted_vruntime / (int64_t)queue->total_weight;
}

static void account_add(sched_queue_t *queue, const sched_entity_t *entity) {
    queue->total_weight += entity->weight;
    queue->weighted_vruntime += (int64_t)entity->weight * (entity->vruntime - queue->zero_vruntime);
}

static void account_remove(sched_queue_t *queue, const sched_entity_t *entity) {
    queue->total_weight -= entity->weight;
    queue->weighted_vruntime -= (int64_t)entity->weight * (entity->vruntime - queue->zero_vruntime);
}

static void move_zero_vruntime(sched_queue_t *queue) {
    if (!queue->ready.root) return;
    int64_t minimum = entity_of(queue->ready.root)->subtree_minimum_vruntime;
    queue->weighted_vruntime -= (minimum - queue->zero_vruntime) * (int64_t)queue->total_weight;
    queue->zero_vruntime = minimum;
}

/* Lag is kept across sleeps and migrations, clamped so a long sleeper gets no burst of extra CPU. */
static void save_lag(const sched_queue_t *queue, sched_entity_t *entity) {
    int64_t limit = LAG_LIMIT_SLICES * virtual_slice(entity);
    int64_t lag = average_vruntime(queue) - entity->vruntime;
    entity->lag = lag > limit ? limit : (lag < -limit ? -limit : lag);
}

/* Joins queue: vruntime from the saved lag, a fresh virtual deadline one slice ahead. */
static void entity_enqueue(sched_queue_t *queue, sched_entity_t *entity) {
    entity->vruntime = average_vruntime(queue) - entity->lag;
    entity->virtual_deadline = entity->vruntime + virtual_slice(entity);
    account_add(queue, entity);
    entity->queue = queue;
    entity->queued = 1;
    balanced_tree_insert(&queue->ready, &entity->node);
    queue->entity_count++;
}

static void entity_dequeue(sched_queue_t *queue, sched_entity_t *entity) {
    save_lag(queue, entity);
    balanced_tree_remove(&queue->ready, &entity->node);
    account_remove(queue, entity);
    entity->queued = 0;
    queue->entity_count--;
}

/* Linux reweight_entity: the lag and the rest of the slice keep their real-time length. */
static void entity_reweight(sched_entity_t *entity, uint32_t weight) {
    if (entity->weight == weight) return;
    if (!entity->queued) {
        entity->lag = entity->lag * (int64_t)entity->weight / (int64_t)weight;
        entity->weight = weight;
        return;
    }
    sched_queue_t *queue = entity->queue;
    int64_t average = average_vruntime(queue);
    balanced_tree_remove(&queue->ready, &entity->node);
    account_remove(queue, entity);
    int64_t lag = (average - entity->vruntime) * (int64_t)entity->weight / (int64_t)weight;
    int64_t remaining = (entity->virtual_deadline - entity->vruntime) * (int64_t)entity->weight / (int64_t)weight;
    entity->weight = weight;
    entity->vruntime = average - lag;
    entity->virtual_deadline = entity->vruntime + remaining;
    account_add(queue, entity);
    balanced_tree_insert(&queue->ready, &entity->node);
}

// ── CPU groups: an entity per group per CPU (Linux group scheduling) ──────────

static sched_queue_t *thread_queue(run_queue_t *run_queue, const thread_t *thread) {
    const sched_group_t *group = thread->group;
    uint32_t cpu = (uint32_t)(run_queue - run_queues);
    if (!group || !group->cpus || cpu >= group->cpu_count) return &run_queue->root;
    return &group->cpus[cpu].queue;
}

/* Linux calc_group_shares, with runnable threads standing in for load: the group's weight split across its CPUs. */
static uint32_t group_cpu_weight(const sched_queue_t *queue) {
    const sched_group_t *group = queue->group;
    uint32_t total = __atomic_load_n(&group->runnable_threads, __ATOMIC_RELAXED);
    uint64_t weight = total && queue->thread_count ? (uint64_t)group->weight * queue->thread_count / total : group->weight;
    return weight < GROUP_WEIGHT_MINIMUM ? GROUP_WEIGHT_MINIMUM : (uint32_t)weight;
}

static void group_weights_refresh(sched_queue_t *queue) {
    for (; queue->entity; queue = queue->parent) entity_reweight(queue->entity, group_cpu_weight(queue));
}

static void thread_counts_adjust(sched_queue_t *queue, int delta) {
    for (; queue; queue = queue->parent) {
        queue->thread_count = (uint32_t)((int)queue->thread_count + delta);
        if (queue->group) __atomic_fetch_add(&queue->group->runnable_threads, (uint32_t)delta, __ATOMIC_RELAXED);
    }
}

/* The thread's pressure states move between task counts in every enclosing group (run queue lock held). */
static void pressure_flags_set(thread_t *thread, uint32_t flags) {
    if (flags == thread->pressure_flags || !thread->group) { thread->pressure_flags = flags; return; }
    uint64_t now = system_timer_nanoseconds();
    for (sched_group_t *group = thread->group; group; group = group->parent)
        pressure_group_change(&group->pressure, thread->pressure_flags, flags, now);
    thread->pressure_flags = flags;
}

/* The thread joins its group's queue; each group queue that was empty joins its parent in turn. */
static void thread_enqueue(run_queue_t *run_queue, thread_t *thread) {
    sched_queue_t *first = thread_queue(run_queue, thread), *queue = first;
    sched_entity_t *entity = &thread->entity;
    thread_counts_adjust(first, 1);
    for (;;) {
        int group_was_idle = queue->entity_count == 0;
        entity_enqueue(queue, entity);
        if (!queue->entity || !group_was_idle) break;
        entity = queue->entity;
        queue = queue->parent;
    }
    group_weights_refresh(first);
    pressure_flags_set(thread, thread->pressure_flags | PRESSURE_TASK_RUNNABLE);
}

static void thread_dequeue(thread_t *thread) {
    sched_queue_t *first = thread->entity.queue, *queue = first;
    sched_entity_t *entity = &thread->entity;
    thread_counts_adjust(first, -1);
    for (;;) {
        entity_dequeue(queue, entity);
        if (!queue->entity || queue->entity_count) break;
        entity = queue->entity;
        queue = queue->parent;
    }
    group_weights_refresh(first);
    pressure_flags_set(thread, thread->pressure_flags & ~PRESSURE_TASK_RUNNABLE);
}

/* A runnable thread that is in no run queue joins one. */
static void enqueue(run_queue_t *queue, thread_t *thread) {
    thread->state = THREAD_READY;
    thread_enqueue(queue, thread);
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

/* Charges an entity in its queue and moves it to its new place; returns 1 when its slice ran out. */
static int entity_charge(sched_entity_t *entity, uint64_t delta) {
    sched_queue_t *queue = entity->queue;
    balanced_tree_remove(&queue->ready, &entity->node);
    int64_t virtual_delta = virtual_from_real(delta, entity->weight);
    entity->vruntime += virtual_delta;
    queue->weighted_vruntime += (int64_t)entity->weight * virtual_delta;
    int expired = entity->vruntime >= entity->virtual_deadline;
    if (expired) entity->virtual_deadline = entity->vruntime + virtual_slice(entity);
    balanced_tree_insert(&queue->ready, &entity->node);
    return expired;
}

/* Charges the running thread and the group entities above it by the CPU clock; 1 when a slice on the way ran out. */
static int account_current(run_queue_t *queue, uint64_t now) {
    thread_t *current = queue->current;
    uint64_t clock = system_timer_cpu_clock();
    if (current == queue->idle_thread || clock <= current->execution_start) return 0;
    uint64_t delta = clock - current->execution_start;
    current->execution_start = clock;
    current->runtime_nanoseconds += delta;
    queue->busy_nanoseconds += delta;
    if (current->group) group_charge(current, delta, now);
    if (!current->entity.queued) return 0;
    int expired = 0;
    for (sched_entity_t *entity = &current->entity; entity; entity = entity->queue->entity) expired |= entity_charge(entity, delta);
    return expired;
}

/* Earliest virtual deadline among eligible entities, O(log n) through the subtree minimum vruntime. */
static sched_entity_t *pick_eligible(const sched_queue_t *queue) {
    balanced_tree_node_t *node = queue->ready.root;
    while (node) {
        if (node->left && vruntime_eligible(queue, entity_of(node->left)->subtree_minimum_vruntime)) { node = node->left; continue; }
        if (vruntime_eligible(queue, entity_of(node)->vruntime)) return entity_of(node);
        node = node->right;
        if (node && !vruntime_eligible(queue, entity_of(node)->subtree_minimum_vruntime)) break;
    }
    balanced_tree_node_t *first = balanced_tree_first(&queue->ready);
    return first ? entity_of(first) : NULL;
}

/* From the root queue down through the picked group entities to a thread (Linux pick_next_entity per level). */
static thread_t *pick_next(run_queue_t *run_queue) {
    sched_queue_t *queue = &run_queue->root;
    for (;;) {
        move_zero_vruntime(queue);
        sched_entity_t *entity = pick_eligible(queue);
        if (!entity) return NULL;
        if (!entity->owned) return thread_of(entity);
        queue = entity->owned;
    }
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
    return queue->in_idle_loop && queue->current == queue->idle_thread && !queue->root.thread_count;
}

uint64_t sched_thread_cpus(const thread_t *thread) { return thread->affinity_mask & thread->cpuset_mask & scheduler_cpu_mask; }

static uint64_t allowed_cpus(const thread_t *thread) {
    uint64_t allowed = sched_thread_cpus(thread);
    return allowed ? allowed : scheduler_cpu_mask;
}

static uint32_t cpu_load(uint32_t cpu) {
    return run_queues[cpu].root.thread_count;
}

uint32_t sched_busy_threads(void) {
    uint32_t busy = 0;
    for (uint32_t cpu = 0; cpu < SMP_MAXIMUM_CPUS; cpu++)
        if (scheduler_cpu_mask & (1ULL << cpu)) busy += cpu_load(cpu);
    return busy;
}

/* Prefer the last CPU when it is idle, then any idle allowed CPU, then the allowed CPU with the fewest runnable threads. */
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

/* Linux find_matching_se: climbs both entities until they sit in the same queue. */
static void matching_entities(const sched_entity_t **first, const sched_entity_t **second) {
    while ((*first)->queue->depth > (*second)->queue->depth) *first = (*first)->queue->entity;
    while ((*second)->queue->depth > (*first)->queue->depth) *second = (*second)->queue->entity;
    while ((*first)->queue != (*second)->queue) {
        *first = (*first)->queue->entity;
        *second = (*second)->queue->entity;
    }
}

/* Wake-up preemption: an eligible entity with an earlier virtual deadline takes the CPU (low latency for interactive threads). */
static void check_preempt(const run_queue_t *queue, const thread_t *woken, uint32_t cpu) {
    const thread_t *current = queue->current;
    if (current == queue->idle_thread || !current->entity.queued) { request_reschedule(cpu); return; }
    const sched_entity_t *woken_entity = &woken->entity, *current_entity = &current->entity;
    matching_entities(&woken_entity, &current_entity);
    if (vruntime_eligible(woken_entity->queue, woken_entity->vruntime) &&
        woken_entity->virtual_deadline < current_entity->virtual_deadline)
        request_reschedule(cpu);
}

static int cpu_takes_threads(uint32_t cpu) {
    return (scheduler_cpu_mask & (1ULL << cpu)) != 0;
}

/* Queue a runnable thread that is in no run queue (new, or moved off a CPU it may not use). */
static void place_thread(thread_t *thread) {
    uint32_t cpu = select_cpu(thread, thread->cpu);
    run_queue_t *queue = &run_queues[cpu];
    uint64_t flags = spinlock_acquire_save(&queue->lock);
    while (!cpu_takes_threads(cpu)) {   // the CPU went offline after select_cpu
        spinlock_release_restore(&queue->lock, flags);
        cpu = select_cpu(thread, thread->cpu);
        queue = &run_queues[cpu];
        flags = spinlock_acquire_save(&queue->lock);
    }
    thread->cpu = cpu;
    enqueue(queue, thread);
    check_preempt(queue, thread, cpu);
    spinlock_release_restore(&queue->lock, flags);
}

/* In-order search through the queue and the group queues below it: the first waiting thread that may run on cpu. */
static thread_t *find_movable(const balanced_tree_node_t *node, uint64_t cpu_bit) {
    if (!node) return NULL;
    thread_t *found = find_movable(node->left, cpu_bit);
    if (found) return found;
    const sched_entity_t *entity = entity_of(node);
    if (entity->owned) found = find_movable(entity->owned->ready.root, cpu_bit);
    else if (!thread_of(entity)->on_cpu && (allowed_cpus(thread_of(entity)) & cpu_bit)) found = thread_of(entity);
    return found ? found : find_movable(node->right, cpu_bit);
}

/* An idle CPU takes one waiting thread from the busiest run queue; returns 1 if it got one. */
static int steal_thread(uint32_t thief) {
    uint32_t victim = NO_CPU, most_waiting = 0;
    for (uint32_t cpu = 0; cpu < SMP_MAXIMUM_CPUS; cpu++) {
        if (cpu == thief || !(scheduler_cpu_mask & (1ULL << cpu))) continue;
        uint32_t waiting = waiting_threads(&run_queues[cpu]);
        if (waiting > most_waiting) { most_waiting = waiting; victim = cpu; }
    }
    if (victim == NO_CPU) return 0;
    run_queue_t *own = &run_queues[thief], *busiest = &run_queues[victim];
    run_queue_lock_pair(own, busiest);
    thread_t *stolen = find_movable(busiest->root.ready.root, 1ULL << thief);
    if (stolen) {
        thread_dequeue(stolen);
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
    uint64_t clock = system_timer_cpu_clock();
    if (thread == sched_current() && clock > thread->execution_start) runtime += clock - thread->execution_start;
    return runtime;
}

void sched_charge_user_time(uint64_t nanoseconds) {
    __atomic_fetch_add(&current_run_queue()->user_nanoseconds, nanoseconds, __ATOMIC_RELAXED);
}

void sched_cpu_statistics(uint32_t cpu, sched_cpu_statistics_t *statistics) {
    const run_queue_t *queue = &run_queues[cpu];
    statistics->busy_nanoseconds = __atomic_load_n(&queue->busy_nanoseconds, __ATOMIC_RELAXED);
    statistics->user_nanoseconds = __atomic_load_n(&queue->user_nanoseconds, __ATOMIC_RELAXED);
    statistics->context_switches = __atomic_load_n(&queue->context_switches, __ATOMIC_RELAXED);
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
    if (waiting_threads(queue) && queue->slice_end > now && queue->slice_end < deadline) deadline = queue->slice_end;
    return deadline;
}

/* The outgoing thread stays queued, leaves the queues (blocked, dead) or is moved after the switch. */
static void put_previous(run_queue_t *queue, thread_t *previous, uint32_t cpu, uint64_t now) {
    account_current(queue, now);
    if (previous->state == THREAD_BLOCKED && previous->wakeup_pending) {
        previous->wakeup_pending = 0;
        previous->state = THREAD_RUNNING;
    }
    if (previous->state != THREAD_RUNNING) {
        thread_dequeue(previous);
        return;
    }
    previous->state = THREAD_READY;
    if (allowed_cpus(previous) & (1ULL << cpu)) return;
    thread_dequeue(previous);
    previous->migrate_after_switch = 1;
}

static uint64_t slice_left(const thread_t *thread) {
    return real_from_virtual(thread->entity.virtual_deadline - thread->entity.vruntime, thread->entity.weight);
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
    if (previous->state == THREAD_READY) previous->involuntary_switches++;
    else previous->voluntary_switches++;
    queue->context_switches++;
    queue->previous = previous;
    queue->current = next;
    cpu->current_thread = next;
    next->state = THREAD_RUNNING;
    next->on_cpu = 1;
    next->cpu = cpu->index;
    next->execution_start = system_timer_cpu_clock();
    queue->slice_end = now + slice_left(next);
    pressure_flags_set(previous, previous->pressure_flags & ~PRESSURE_TASK_RUNNING);
    pressure_flags_set(next, next->pressure_flags | PRESSURE_TASK_RUNNING);
    // Syscall entry and ring-3 interrupts must land on the incoming thread's kernel stack.
    if (next->kernel_stack) {
        cpu->kernel_rsp = (uint64_t)next->kernel_stack;
        gdt_set_tss_rsp0(cpu->index, (uint64_t)next->kernel_stack);
    }
    // The kernel never touches SSE, so the live FPU registers belong to the previous thread's user code.
    __asm__ volatile ("fxsave (%0)" :: "r"(previous->fpu_state) : "memory");
    __asm__ volatile ("fxrstor (%0)" :: "r"(next->fpu_state) : "memory");
    msr_write(MSR_FS_BASE, next->fs_base);
    msr_write(MSR_KERNEL_GS_BASE, next->gs_base);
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
    thread_t *next = cpu_takes_threads(cpu->index) ? pick_next(queue) : NULL;
    if (!next) next = queue->idle_thread;
    if (next == previous) {
        previous->state = THREAD_RUNNING;
        queue->slice_end = now + slice_left(previous);
        timer_program_current_cpu(scheduler_deadline(queue, now));
        spinlock_release(&queue->lock);
    } else {
        switch_to(queue, cpu, previous, next, now);
    }
    kernel_lock_reacquire(previous, kernel_lock_depth);
}

/* First code of every new thread (called from thread_entry_trampoline): finish the switch; kernel threads take the kernel lock. */
void sched_thread_start(void) {
    finish_switch(current_run_queue());
    thread_t *thread = sched_current();
    if (!thread->starts_without_kernel_lock) kernel_lock_reacquire(thread, 1);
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
    thread->entity = (sched_entity_t){ .weight = sched_nice_weight(thread->nice) };
    thread->pressure_flags = 0;
    thread->affinity_mask = inherit ? parent->affinity_mask : ALL_CPUS;
    thread->cpuset_mask = inherit ? parent->cpuset_mask : ALL_CPUS;
    thread->cpu = parent ? parent->cpu : 0;
    timer_event_initialize(&thread->sleep_timer, sleep_timer_expired);
}

void sched_add_thread(thread_t *thread) {
    thread->entity.lag = 0;
    place_thread(thread);
}

void sched_yield(void) {
    uint64_t flags = interrupts_save_and_disable();
    run_queue_t *queue = current_run_queue();
    spinlock_acquire(&queue->lock);
    thread_t *current = queue->current;
    if (current != queue->idle_thread) {
        account_current(queue, system_timer_nanoseconds());
        sched_entity_t *entity = &current->entity;
        balanced_tree_remove(&entity->queue->ready, &entity->node);
        entity->virtual_deadline = entity->vruntime + virtual_slice(entity);
        balanced_tree_insert(&entity->queue->ready, &entity->node);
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
        if (thread->cpu != source_cpu || !cpu_takes_threads(target_cpu)) { run_queue_unlock_pair(source, target); continue; }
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

/* One of the masks changed: a thread now on a CPU it may not use leaves it (a running one at its next reschedule). */
static void cpus_changed(thread_t *thread, uint64_t *mask, uint64_t value) {
    uint64_t flags = interrupts_save_and_disable();
    run_queue_t *queue = lock_thread_run_queue(thread);
    *mask = value;
    uint64_t cpu_bit = 1ULL << thread->cpu;
    int allowed = (allowed_cpus(thread) & cpu_bit) != 0;
    int move = thread->entity.queued && queue->current != thread && !allowed;
    if (move) {
        thread_dequeue(thread);
    } else if (queue->current == thread && !allowed) {
        request_reschedule(thread->cpu);
    }
    spinlock_release(&queue->lock);
    if (move) place_thread(thread);
    interrupts_restore(flags);
}

int sched_set_affinity(thread_t *thread, uint64_t mask) {
    if (!(mask & thread->cpuset_mask & scheduler_cpu_mask)) return -1;
    cpus_changed(thread, &thread->affinity_mask, mask);
    return 0;
}

void sched_set_cpuset(thread_t *thread, uint64_t mask) { cpus_changed(thread, &thread->cpuset_mask, mask); }

static int nice_clamp(int nice) {
    if (nice < SCHED_NICE_MINIMUM) return SCHED_NICE_MINIMUM;
    return nice > SCHED_NICE_MAXIMUM ? SCHED_NICE_MAXIMUM : nice;
}

uint32_t sched_nice_weight(int nice) { return nice_to_weight[nice_clamp(nice) - SCHED_NICE_MINIMUM]; }

void sched_set_nice(thread_t *thread, int nice) {
    uint64_t flags = interrupts_save_and_disable();
    run_queue_t *queue = lock_thread_run_queue(thread);
    if (queue->current == thread) account_current(queue, system_timer_nanoseconds());
    thread->nice = nice_clamp(nice);
    entity_reweight(&thread->entity, sched_nice_weight(thread->nice));
    spinlock_release(&queue->lock);
    interrupts_restore(flags);
}

/* The thread leaves its group's queues and pressure counts and joins the new group's. */
void sched_set_group(thread_t *thread, sched_group_t *group) {
    uint64_t flags = interrupts_save_and_disable();
    run_queue_t *queue = lock_thread_run_queue(thread);
    int running = queue->current == thread, queued = thread->entity.queued;
    if (running) account_current(queue, system_timer_nanoseconds());
    if (queued) thread_dequeue(thread);
    uint32_t pressure_flags = thread->pressure_flags;
    pressure_flags_set(thread, 0);
    thread->group = group;
    pressure_flags_set(thread, pressure_flags);
    if (queued) thread_enqueue(queue, thread);
    if (running) request_reschedule(thread->cpu);
    spinlock_release(&queue->lock);
    interrupts_restore(flags);
}

static uint32_t highest_cpu_count(void) {
    return scheduler_cpu_mask ? 64u - (uint32_t)__builtin_clzll(scheduler_cpu_mask) : 1u;
}

/* A child group gets an entity and a queue on every CPU, under its parent's queue there (the root group uses the CPU queues). */
int sched_group_initialize(sched_group_t *group, sched_group_t *parent) {
    *group = (sched_group_t){ .parent = parent, .weight = NICE_0_WEIGHT, .period_nanoseconds = DEFAULT_PERIOD_NANOSECONDS,
                              .lock = SPINLOCK_INITIALIZER };
    pressure_group_initialize(&group->pressure, system_timer_nanoseconds());
    if (!parent) return 0;
    uint32_t count = parent->cpus ? parent->cpu_count : highest_cpu_count();
    group->cpus = kmalloc(count * sizeof *group->cpus);
    if (!group->cpus) return -1;
    group->cpu_count = count;
    for (uint32_t cpu = 0; cpu < count; cpu++) {
        sched_group_cpu_t *slot = &group->cpus[cpu];
        queue_initialize(&slot->queue);
        slot->queue.parent = parent->cpus ? &parent->cpus[cpu].queue : &run_queues[cpu].root;
        slot->queue.depth = slot->queue.parent->depth + 1;
        slot->queue.entity = &slot->entity;
        slot->queue.group = group;
        slot->entity = (sched_entity_t){ .weight = NICE_0_WEIGHT, .owned = &slot->queue };
    }
    return 0;
}

void sched_group_destroy(sched_group_t *group) { kfree(group->cpus); }

void sched_group_set_weight(sched_group_t *group, uint32_t weight) {
    group->weight = weight;
    for (uint32_t cpu = 0; cpu < group->cpu_count; cpu++) {
        run_queue_t *queue = &run_queues[cpu];
        uint64_t flags = spinlock_acquire_save(&queue->lock);
        entity_reweight(&group->cpus[cpu].entity, group_cpu_weight(&group->cpus[cpu].queue));
        spinlock_release_restore(&queue->lock, flags);
    }
}

/* The memory agent's reclaim and the block layer mark the current thread stalled around a wait. */
static void stall_flags_change(uint32_t set, uint32_t clear) {
    uint64_t flags = interrupts_save_and_disable();
    thread_t *thread = sched_current();
    if (!is_idle_thread(thread)) {
        run_queue_t *queue = current_run_queue();
        spinlock_acquire(&queue->lock);
        pressure_flags_set(thread, (thread->pressure_flags | set) & ~clear);
        spinlock_release(&queue->lock);
    }
    interrupts_restore(flags);
}

static uint32_t stall_flag(pressure_resource_t resource) {
    return resource == PRESSURE_MEMORY ? PRESSURE_TASK_MEMORY_STALL : PRESSURE_TASK_IO_STALL;
}

void sched_pressure_stall_begin(pressure_resource_t resource) { stall_flags_change(stall_flag(resource), 0); }

void sched_pressure_stall_end(pressure_resource_t resource) { stall_flags_change(0, stall_flag(resource)); }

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
    int waiting = waiting_threads(queue) != 0;
    int busy = queue->current != queue->idle_thread;
    if (busy && (account_current(queue, now) || now >= queue->slice_end) && waiting)
        cpu->reschedule_requested = 1;
    if (busy && queue->current->entity.queued) group_weights_refresh(queue->current->entity.queue);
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
    queue_initialize(&queue->root);
    queue->idle_thread = idle;
    queue->current = idle;
    cpu->current_thread = idle;
    cpu->active_pagemap = (uint64_t)kernel_pagemap;
}

// ── CPU offline (docs/scheduler.md, "CPU offline and online") ─────────────

/* The leftmost queued thread, searched through the group queues too. */
static thread_t *first_queued_thread(const balanced_tree_node_t *node) {
    if (!node) return NULL;
    thread_t *found = first_queued_thread(node->left);
    if (found) return found;
    const sched_entity_t *entity = entity_of(node);
    found = entity->owned ? first_queued_thread(entity->owned->ready.root) : thread_of(entity);
    return found ? found : first_queued_thread(node->right);
}

/* The CPU's bit is already out of scheduler_cpu_mask, so place_thread picks an online CPU for each thread. */
static void migrate_queued_threads(run_queue_t *queue) {
    for (;;) {
        spinlock_acquire(&queue->lock);
        thread_t *thread = first_queued_thread(queue->root.ready.root);
        if (thread) thread_dequeue(thread);
        spinlock_release(&queue->lock);
        if (!thread) return;
        place_thread(thread);
    }
}

/* Runs on the leaving CPU in its idle loop, interrupts off: hands over its work and parks for good. */
static void __attribute__((noreturn)) cpu_leave(per_cpu_t *cpu, run_queue_t *queue) {
    migrate_queued_threads(queue);
    timer_migrate_cpu(cpu->index, BOOTSTRAP_CPU);
    request_reschedule(BOOTSTRAP_CPU);   // reprograms its timer for the events it took over
    queue->in_idle_loop = 0;
    cpu->idle = 0;
    smp_offline_current_cpu();
}

int sched_cpu_offline(uint32_t cpu) {
    uint64_t bit = 1ULL << cpu;
    if (cpu == BOOTSTRAP_CPU || cpu >= SMP_MAXIMUM_CPUS || !(scheduler_cpu_mask & bit)) return -EINVAL;
    __atomic_and_fetch(&scheduler_cpu_mask, ~bit, __ATOMIC_SEQ_CST);
    __atomic_or_fetch(&offline_requested_mask, bit, __ATOMIC_SEQ_CST);
    request_reschedule(cpu);
    if (smp_wait_for_cpu_offline(cpu, tick_count + OFFLINE_TIMEOUT_TICKS)) return 0;
    if (__atomic_fetch_and(&offline_requested_mask, ~bit, __ATOMIC_SEQ_CST) & bit) {
        __atomic_or_fetch(&scheduler_cpu_mask, bit, __ATOMIC_SEQ_CST);   // it never started leaving: it stays
        return -EBUSY;
    }
    smp_wait_for_cpu_offline(cpu, 0);   // it is on its way out with interrupts off
    return 0;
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
        uint64_t bit = 1ULL << cpu->index;
        if ((offline_requested_mask & bit) && (__atomic_fetch_and(&offline_requested_mask, ~bit, __ATOMIC_SEQ_CST) & bit))
            cpu_leave(cpu, queue);
        if (cpu->reschedule_requested || queue->root.thread_count || steal_thread(cpu->index)) {
            schedule();
            continue;
        }
        // No periodic tick while idle: only the earliest timer event may wake this CPU.
        cpu->idle = 1;
        uint64_t next_event = timer_program_current_cpu(0);
        if (!cpu->reschedule_requested && !queue->root.thread_count) cpu_idle_enter(next_event);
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
