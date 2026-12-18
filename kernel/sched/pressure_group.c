/* kernel/sched/pressure_group.c — PSI states, totals and lazily updated averages; see docs/kernel/scheduler.md ("Pressure"). */
#include "pressure_group.h"

#define PERIOD_NANOSECONDS        2000000000ULL     /* Linux PSI_FREQ */
#define FIXED_SHIFT               11
#define PERCENT                   100ULL
#define NANOSECONDS_PER_MICROSECOND 1000ULL
#define MEMORY_STALL_RUNNING      4                 /* index in tasks[]: stalled and on a CPU */

/* Linux EXP_10s, EXP_60s, EXP_300s: 1/exp(2s/window) in fixed point. */
static const uint64_t decay_factors[PRESSURE_AVERAGE_COUNT] = { 1677, 1981, 2034 };

static uint32_t state_bit(pressure_resource_t resource, pressure_kind_t kind) {
    return 1u << (resource * PRESSURE_KIND_COUNT + kind);
}

static uint32_t task_count(const pressure_group_t *group, uint32_t flag) {
    uint32_t index = 0;
    while (!(flag & 1u)) { flag >>= 1; index++; }
    return group->tasks[index];
}

/* Linux test_state, over the group's tasks on all CPUs together. */
static uint32_t states_compute(const pressure_group_t *group) {
    uint32_t runnable = task_count(group, PRESSURE_TASK_RUNNABLE), running = task_count(group, PRESSURE_TASK_RUNNING);
    uint32_t memory = task_count(group, PRESSURE_TASK_MEMORY_STALL), io = task_count(group, PRESSURE_TASK_IO_STALL);
    uint32_t states = 0;
    if (runnable > running) states |= state_bit(PRESSURE_CPU, PRESSURE_SOME);
    if (runnable && !running) states |= state_bit(PRESSURE_CPU, PRESSURE_FULL);
    if (memory) states |= state_bit(PRESSURE_MEMORY, PRESSURE_SOME);
    if (memory && running == group->tasks[MEMORY_STALL_RUNNING]) states |= state_bit(PRESSURE_MEMORY, PRESSURE_FULL);
    if (io) states |= state_bit(PRESSURE_IO, PRESSURE_SOME);
    if (io && !running) states |= state_bit(PRESSURE_IO, PRESSURE_FULL);
    return states;
}

static void totals_advance(pressure_group_t *group, uint64_t now) {
    if (now <= group->state_start) return;
    uint64_t elapsed = now - group->state_start;
    for (uint32_t state = 0; state < PRESSURE_STATE_COUNT; state++)
        if (group->states & (1u << state)) group->total[state] += elapsed;
    group->state_start = now;
}

void pressure_group_initialize(pressure_group_t *group, uint64_t now) {
    *group = (pressure_group_t){ .lock = SPINLOCK_INITIALIZER, .state_start = now, .average_last = now,
                                 .average_next = now + PERIOD_NANOSECONDS };
}

static void tasks_adjust(pressure_group_t *group, uint32_t flags, int delta) {
    for (uint32_t index = 0; index < PRESSURE_TASK_STATE_COUNT - 1; index++)
        if (flags & (1u << index)) group->tasks[index] = (uint32_t)((int)group->tasks[index] + delta);
    uint32_t both = PRESSURE_TASK_RUNNING | PRESSURE_TASK_MEMORY_STALL;
    if ((flags & both) == both) group->tasks[MEMORY_STALL_RUNNING] = (uint32_t)((int)group->tasks[MEMORY_STALL_RUNNING] + delta);
}

void pressure_group_change(pressure_group_t *group, uint32_t old_flags, uint32_t new_flags, uint64_t now) {
    uint64_t interrupts = spinlock_acquire_save(&group->lock);
    totals_advance(group, now);
    tasks_adjust(group, old_flags, -1);
    tasks_adjust(group, new_flags, 1);
    group->states = states_compute(group);
    spinlock_release_restore(&group->lock, interrupts);
}

/* Linux calc_load and fixed_power_int: one exponential decay step, and exp to the power of count. */
static uint64_t decay_step(uint64_t average, uint64_t factor, uint64_t sample) {
    uint64_t result = average * factor + sample * (PRESSURE_FIXED_ONE - factor);
    if (sample >= average) result += PRESSURE_FIXED_ONE - 1;
    return result >> FIXED_SHIFT;
}

static uint64_t factor_power(uint64_t factor, uint64_t count) {
    uint64_t result = PRESSURE_FIXED_ONE;
    while (count) {
        if (count & 1) result = (result * factor + PRESSURE_FIXED_ONE / 2) >> FIXED_SHIFT;
        count >>= 1;
        if (count) factor = (factor * factor + PRESSURE_FIXED_ONE / 2) >> FIXED_SHIFT;
    }
    return result;
}

/* Linux update_averages: periods without a reader decay the averages as idle periods would. */
static void averages_update(pressure_group_t *group, uint64_t now) {
    if (now < group->average_next) return;
    uint64_t missed = (now - group->average_next) / PERIOD_NANOSECONDS;
    uint64_t period = now - group->average_last;
    for (uint32_t state = 0; state < PRESSURE_STATE_COUNT; state++) {
        uint64_t stalled = group->total[state] - group->average_total[state];
        if (stalled > period) stalled = period;
        uint64_t sample = stalled * PERCENT * PRESSURE_FIXED_ONE / period;
        for (uint32_t window = 0; window < PRESSURE_AVERAGE_COUNT; window++) {
            uint64_t *average = &group->average[state][window];
            if (missed) *average = decay_step(*average, factor_power(decay_factors[window], missed), 0);
            *average = decay_step(*average, decay_factors[window], sample);
        }
        group->average_total[state] = group->total[state];
    }
    group->average_last = now;
    group->average_next += (missed + 1) * PERIOD_NANOSECONDS;
}

void pressure_group_read(pressure_group_t *group, pressure_resource_t resource, uint64_t now, pressure_reading_t *reading) {
    uint64_t interrupts = spinlock_acquire_save(&group->lock);
    totals_advance(group, now);
    averages_update(group, now);
    for (uint32_t kind = 0; kind < PRESSURE_KIND_COUNT; kind++) {
        uint32_t state = resource * PRESSURE_KIND_COUNT + kind;
        for (uint32_t window = 0; window < PRESSURE_AVERAGE_COUNT; window++) reading->average[kind][window] = group->average[state][window];
        reading->total_microseconds[kind] = group->total[state] / NANOSECONDS_PER_MICROSECOND;
    }
    spinlock_release_restore(&group->lock, interrupts);
}
