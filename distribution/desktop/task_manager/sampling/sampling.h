/* distribution/desktop/task_manager/sampling/sampling.h — the processes and the machine's load, read from /proc once a second (docs/desktop/task-manager.md#sampling). */
#pragma once
#include <stdint.h>

#define SAMPLING_NAME_CAPACITY    64
#define SAMPLING_HISTORY_LENGTH   60       /* one minute of samples */
#define SAMPLING_PROCESSOR_LIMIT  8        /* processors with a graph of their own */
#define SAMPLING_PROCESSOR_NAME   64

typedef struct {
    int      pid;
    char     program[SAMPLING_NAME_CAPACITY];   /* argv[0] without its folder, or the kernel's command name */
    char     state;                              /* 'R', 'S', 'D', 'T' or 'Z' from /proc/<pid>/stat */
    int      kernel_thread;                      /* no command line: a thread of the kernel */
    int      nice, threads;
    uint64_t ticks;                              /* user and system time in clock ticks */
    uint64_t resident_bytes;
    float    cpu_percent;                        /* its share of every processor since the last sample */
} process_sample_t;

/* A load over the last minute: a ring of percents. */
typedef struct {
    float values[SAMPLING_HISTORY_LENGTH];
    int   next, count;
} sampling_history_t;

typedef struct {
    uint64_t busy_ticks, total_ticks;            /* from its line of /proc/stat */
    float    percent;
    sampling_history_t history;
} processor_sample_t;

typedef struct {
    process_sample_t  *processes;                /* sorted by pid, for the next sample's bsearch */
    int                count, capacity;
    process_sample_t  *previous;
    int                previous_count, previous_capacity;
    processor_sample_t all;                      /* the "cpu" line: every processor together */
    processor_sample_t processors[SAMPLING_PROCESSOR_LIMIT];
    int                processor_count;          /* every online processor, also those past the limit */
    char               processor_name[SAMPLING_PROCESSOR_NAME];   /* the CPUID brand string */
    int                thread_count;
    uint64_t           memory_total, memory_available, memory_cached;   /* bytes, from /proc/meminfo */
    sampling_history_t memory_history;           /* percent in use */
} sampling_t;

/* Reads /proc again: every process and the processor and memory load; 0, or -1 when /proc or memory is missing. */
int  sampling_update(sampling_t *sampling);
void sampling_free(sampling_t *sampling);
/* The history oldest first into values (SAMPLING_HISTORY_LENGTH of room); returns how many. */
int  sampling_history_values(const sampling_history_t *history, float *values);
