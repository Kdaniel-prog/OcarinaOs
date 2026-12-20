/* distribution/desktop/task_manager/sampling/sampling.c — /proc/stat, /proc/meminfo and /proc/<pid>/{stat,cmdline} (docs/desktop/task-manager.md#sampling). */
#include "task_manager/sampling/sampling.h"
#include "processor_name/processor_name.h"
#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define PROCESSOR_FIELDS   8

static int pid_compare(const void *left, const void *right) {
    const process_sample_t *first = left, *second = right;
    return (first->pid > second->pid) - (first->pid < second->pid);
}

static void history_push(sampling_history_t *history, float value) {
    history->values[history->next] = value;
    history->next = (history->next + 1) % SAMPLING_HISTORY_LENGTH;
    if (history->count < SAMPLING_HISTORY_LENGTH) history->count++;
}

int sampling_history_values(const sampling_history_t *history, float *values) {
    int oldest = (history->next - history->count + SAMPLING_HISTORY_LENGTH) % SAMPLING_HISTORY_LENGTH;
    for (int index = 0; index < history->count; index++) values[index] = history->values[(oldest + index) % SAMPLING_HISTORY_LENGTH];
    return history->count;
}

/* "user nice system idle iowait irq softirq steal": busy is all but idle and iowait. Returns the ticks since the last sample. */
static uint64_t processor_update(processor_sample_t *processor, const char *fields) {
    unsigned long long values[PROCESSOR_FIELDS] = { 0 };
    sscanf(fields, "%llu %llu %llu %llu %llu %llu %llu %llu", &values[0], &values[1], &values[2], &values[3], &values[4], &values[5], &values[6], &values[7]);
    uint64_t busy = 0, total = 0;
    for (int index = 0; index < PROCESSOR_FIELDS; index++) {
        total += values[index];
        if (index != 3 && index != 4) busy += values[index];
    }
    uint64_t elapsed = processor->total_ticks && total > processor->total_ticks ? total - processor->total_ticks : 0;
    processor->percent = elapsed && busy >= processor->busy_ticks ? 100.0f * (float)(busy - processor->busy_ticks) / (float)elapsed : 0;
    processor->busy_ticks = busy;
    processor->total_ticks = total;
    history_push(&processor->history, processor->percent);
    return elapsed;
}

/* The "cpu" line and one "cpuN" line per online processor; returns the ticks of every processor since the last sample. */
static uint64_t processors_read(sampling_t *sampling) {
    FILE *file = fopen("/proc/stat", "r");
    if (!file) return 0;
    char line[256];
    uint64_t elapsed = 0;
    int count = 0;
    while (fgets(line, sizeof(line), file) && strncmp(line, "cpu", 3) == 0) {
        if (line[3] == ' ') { elapsed = processor_update(&sampling->all, line + 3); continue; }
        if (count < SAMPLING_PROCESSOR_LIMIT) processor_update(&sampling->processors[count], strchr(line, ' ') ? strchr(line, ' ') : line);
        count++;
    }
    fclose(file);
    sampling->processor_count = count ? count : 1;
    return elapsed;
}

static void memory_read(sampling_t *sampling) {
    FILE *file = fopen("/proc/meminfo", "r");
    if (!file) return;
    char line[128];
    unsigned long long kilobytes;
    while (fgets(line, sizeof(line), file)) {
        if (sscanf(line, "MemTotal: %llu", &kilobytes) == 1) sampling->memory_total = kilobytes * 1024;
        else if (sscanf(line, "MemAvailable: %llu", &kilobytes) == 1) sampling->memory_available = kilobytes * 1024;
        else if (sscanf(line, "Cached: %llu", &kilobytes) == 1) sampling->memory_cached = kilobytes * 1024;
    }
    fclose(file);
    uint64_t used = sampling->memory_total > sampling->memory_available ? sampling->memory_total - sampling->memory_available : 0;
    history_push(&sampling->memory_history, sampling->memory_total ? 100.0f * (float)used / (float)sampling->memory_total : 0);
}

/* argv[0] without its folder ("/usr/bin/ocarina-files", "C:\Games\game.exe"); a kernel thread has no command line. */
static void program_read(int pid, process_sample_t *sample) {
    char path[48], command[256];
    snprintf(path, sizeof(path), "/proc/%d/cmdline", pid);
    FILE *file = fopen(path, "r");
    if (!file) return;
    size_t length = fread(command, 1, sizeof(command) - 1, file);
    fclose(file);
    command[length] = 0;
    sample->kernel_thread = command[0] == 0;
    const char *name = command;
    for (const char *character = command; *character; character++)
        if (*character == '/' || *character == '\\') name = character + 1;
    if (*name) snprintf(sample->program, sizeof(sample->program), "%.*s", SAMPLING_NAME_CAPACITY - 1, name);
}

/* "pid (comm) state" and then fields 4 to 52: utime and stime are fields 14 and 15, nice 19, num_threads 20, rss (pages) 24. */
static int process_read(int pid, process_sample_t *sample) {
    char path[48], text[640];
    snprintf(path, sizeof(path), "/proc/%d/stat", pid);
    FILE *file = fopen(path, "r");
    if (!file) return -1;
    size_t length = fread(text, 1, sizeof(text) - 1, file);
    fclose(file);
    text[length] = 0;
    char *open = strchr(text, '('), *close = strrchr(text, ')');
    if (!open || !close || close < open || !close[1]) return -1;
    *sample = (process_sample_t){ .pid = pid };
    snprintf(sample->program, sizeof(sample->program), "%.*s", (int)(close - open - 1), open + 1);
    unsigned long long user, system, resident;
    if (sscanf(close + 2, "%c %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %llu %llu %*s %*s %*s %d %d %*s %*s %*s %llu",
               &sample->state, &user, &system, &sample->nice, &sample->threads, &resident) != 6) return -1;
    sample->ticks = user + system;
    sample->resident_bytes = resident * (uint64_t)sysconf(_SC_PAGESIZE);
    program_read(pid, sample);
    return 0;
}

static int processes_read(sampling_t *sampling) {
    DIR *directory = opendir("/proc");
    if (!directory) return -1;
    struct dirent *entry;
    sampling->thread_count = 0;
    while ((entry = readdir(directory))) {
        if (!isdigit((unsigned char)entry->d_name[0])) continue;
        if (sampling->count == sampling->capacity) {
            int capacity = sampling->capacity ? 2 * sampling->capacity : 64;
            process_sample_t *grown = realloc(sampling->processes, (size_t)capacity * sizeof(*grown));
            if (!grown) { closedir(directory); return -1; }
            sampling->processes = grown;
            sampling->capacity = capacity;
        }
        process_sample_t *sample = &sampling->processes[sampling->count];
        if (process_read(atoi(entry->d_name), sample) < 0) continue;
        sampling->thread_count += sample->threads;
        sampling->count++;
    }
    closedir(directory);
    qsort(sampling->processes, (size_t)sampling->count, sizeof(process_sample_t), pid_compare);
    return 0;
}

int sampling_update(sampling_t *sampling) {
    if (!sampling->processor_name[0]) processor_name_read(sampling->processor_name, sizeof(sampling->processor_name));
    process_sample_t *spare = sampling->previous;
    int spare_capacity = sampling->previous_capacity;
    sampling->previous = sampling->processes;
    sampling->previous_count = sampling->count;
    sampling->previous_capacity = sampling->capacity;
    sampling->processes = spare;
    sampling->capacity = spare_capacity;
    sampling->count = 0;
    uint64_t elapsed = processors_read(sampling);
    memory_read(sampling);
    if (processes_read(sampling) < 0) return -1;
    for (int index = 0; index < sampling->count; index++) {
        process_sample_t *sample = &sampling->processes[index];
        const process_sample_t *before = bsearch(sample, sampling->previous, (size_t)sampling->previous_count, sizeof(process_sample_t), pid_compare);
        sample->cpu_percent = before && elapsed && sample->ticks >= before->ticks ? 100.0f * (float)(sample->ticks - before->ticks) / (float)elapsed : 0;
    }
    return 0;
}

void sampling_free(sampling_t *sampling) {
    free(sampling->processes);
    free(sampling->previous);
    *sampling = (sampling_t){ 0 };
}
