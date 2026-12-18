/* kernel/sched/pressure_group.h — pressure stall information (Linux PSI) of one CPU group; see docs/kernel/scheduler.md ("Pressure"). */
#pragma once
#include <stdint.h>
#include "hal/cpu/spinlock.h"

typedef enum { PRESSURE_CPU, PRESSURE_MEMORY, PRESSURE_IO, PRESSURE_RESOURCE_COUNT } pressure_resource_t;
typedef enum { PRESSURE_SOME, PRESSURE_FULL, PRESSURE_KIND_COUNT } pressure_kind_t;

#define PRESSURE_STATE_COUNT    (PRESSURE_RESOURCE_COUNT * PRESSURE_KIND_COUNT)
#define PRESSURE_AVERAGE_COUNT  3                 /* avg10, avg60, avg300 */
#define PRESSURE_FIXED_ONE      2048              /* Linux FIXED_1: averages are percent in 11-bit fixed point */

/* Task states a thread is counted in (thread_t.pressure_flags). */
#define PRESSURE_TASK_RUNNABLE      0x1           /* queued, waiting or running */
#define PRESSURE_TASK_RUNNING       0x2           /* on a CPU */
#define PRESSURE_TASK_MEMORY_STALL  0x4           /* reclaim, swap-in, an OOM victim's exit (memory agent hook) */
#define PRESSURE_TASK_IO_STALL      0x8           /* waiting for block I/O */
#define PRESSURE_TASK_STATE_COUNT   5             /* the four flags, then memory stall while running */

typedef struct pressure_group {
    spinlock_t lock;
    uint32_t   tasks[PRESSURE_TASK_STATE_COUNT];
    uint32_t   states;                                   /* bit per active (resource, kind) */
    uint64_t   state_start;
    uint64_t   total[PRESSURE_STATE_COUNT];              /* nanoseconds spent in each state */
    uint64_t   average[PRESSURE_STATE_COUNT][PRESSURE_AVERAGE_COUNT];
    uint64_t   average_total[PRESSURE_STATE_COUNT];      /* totals when the averages were last updated */
    uint64_t   average_last, average_next;
} pressure_group_t;

typedef struct {
    uint64_t average[PRESSURE_KIND_COUNT][PRESSURE_AVERAGE_COUNT];
    uint64_t total_microseconds[PRESSURE_KIND_COUNT];
} pressure_reading_t;

void pressure_group_initialize(pressure_group_t *group, uint64_t now);
/* A thread moved from flags old_flags to new_flags; any context (interrupts off inside). */
void pressure_group_change(pressure_group_t *group, uint32_t old_flags, uint32_t new_flags, uint64_t now);
/* The "some" and "full" averages and totals of one resource, updated to now. */
void pressure_group_read(pressure_group_t *group, pressure_resource_t resource, uint64_t now, pressure_reading_t *reading);
