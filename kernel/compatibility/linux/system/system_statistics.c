/* kernel/compatibility/linux/system/system_statistics.c — /proc/stat and /proc/uptime: CPU time per CPU, switches, boot time, process counts; see docs/kernel/linux-abi.md ("proc"). */
#include "system_statistics.h"
#include "compatibility/linux/process/task.h"
#include "lib/text/text.h"
#include "mm/heap/heap.h"
#include "sched/sched.h"
#include "vfs/pseudo_filesystems/ramfs/ramfs.h"
#include "hal/platform/time/system_timer.h"

#define TEXT_CAPACITY           8192
#define MAXIMUM_CPUS            64
#define NANOSECONDS_PER_SECOND  1000000000ULL
#define CENTISECONDS_PER_SECOND 100ULL

typedef struct { uint64_t user, system, idle; } cpu_times_t;

static cpu_times_t cpu_times(uint32_t cpu, uint64_t now) {
    sched_cpu_statistics_t statistics;
    sched_cpu_statistics(cpu, &statistics);
    uint64_t busy = statistics.busy_nanoseconds < now ? statistics.busy_nanoseconds : now;
    uint64_t user = statistics.user_nanoseconds < busy ? statistics.user_nanoseconds : busy;
    return (cpu_times_t){ .user = accounting_clock_ticks(user), .system = accounting_clock_ticks(busy - user),
                          .idle = accounting_clock_ticks(now - busy) };
}

/* "cpu  user nice system idle iowait irq softirq steal guest guest_nice" in clock ticks; nice, iowait and the rest stay 0. */
static void cpu_line(text_t *text, const char *name, const cpu_times_t *times) {
    text_append(text, name);
    text_append_character(text, ' ');
    text_append_decimal(text, times->user);
    text_append(text, " 0 ");
    text_append_decimal(text, times->system);
    text_append_character(text, ' ');
    text_append_decimal(text, times->idle);
    text_append(text, " 0 0 0 0 0 0\n");
}

static void stat_text(text_t *text) {
    uint64_t now = system_timer_nanoseconds(), switches = 0;
    cpu_times_t total = { 0 };
    uint64_t online = sched_online_cpu_mask();
    for (uint32_t cpu = 0; cpu < MAXIMUM_CPUS; cpu++) {
        if (!(online & (1ULL << cpu))) continue;
        cpu_times_t times = cpu_times(cpu, now);
        total.user += times.user; total.system += times.system; total.idle += times.idle;
    }
    cpu_line(text, "cpu ", &total);
    for (uint32_t cpu = 0; cpu < MAXIMUM_CPUS; cpu++) {
        if (!(online & (1ULL << cpu))) continue;
        char name[16];
        text_t label = TEXT_INITIALIZER(name);
        text_append(&label, "cpu");
        text_append_decimal(&label, cpu);
        cpu_times_t times = cpu_times(cpu, now);
        cpu_line(text, name, &times);
        sched_cpu_statistics_t statistics;
        sched_cpu_statistics(cpu, &statistics);
        switches += statistics.context_switches;
    }
    text_append(text, "ctxt ");
    text_append_decimal(text, switches);
    text_append(text, "\nbtime ");
    text_append_decimal(text, (uint64_t)linux_realtime_seconds() - now / NANOSECONDS_PER_SECOND);
    text_append(text, "\nprocesses ");
    text_append_decimal(text, linux_processes_created());
    text_append(text, "\nprocs_running ");
    text_append_decimal(text, sched_busy_threads());
    text_append(text, "\nprocs_blocked 0\n");
}

static void centiseconds_append(text_t *text, uint64_t nanoseconds) {
    uint64_t centiseconds = nanoseconds / (NANOSECONDS_PER_SECOND / CENTISECONDS_PER_SECOND);
    text_append_decimal(text, centiseconds / CENTISECONDS_PER_SECOND);
    text_append_character(text, '.');
    uint64_t fraction = centiseconds % CENTISECONDS_PER_SECOND;
    if (fraction < 10) text_append_character(text, '0');
    text_append_decimal(text, fraction);
}

/* "uptime idle": seconds since boot and the idle time summed over every CPU. */
static void uptime_text(text_t *text) {
    uint64_t now = system_timer_nanoseconds(), idle = 0, online = sched_online_cpu_mask();
    for (uint32_t cpu = 0; cpu < MAXIMUM_CPUS; cpu++) {
        if (!(online & (1ULL << cpu))) continue;
        sched_cpu_statistics_t statistics;
        sched_cpu_statistics(cpu, &statistics);
        idle += now > statistics.busy_nanoseconds ? now - statistics.busy_nanoseconds : 0;
    }
    centiseconds_append(text, now);
    text_append_character(text, ' ');
    centiseconds_append(text, idle);
    text_append_character(text, '\n');
}

static int64_t generated_read(void (*generate)(text_t *text), void *buffer, uint64_t offset, uint64_t length) {
    char *content = kmalloc(TEXT_CAPACITY);
    if (!content) return -ENOMEM;
    text_t text = { content, 0, TEXT_CAPACITY, 0 };
    content[0] = '\0';
    generate(&text);
    int64_t result = 0;
    if (offset < text.length) {
        result = (int64_t)(length < text.length - offset ? length : text.length - offset);
        memory_copy(buffer, content + offset, (uint64_t)result);
    }
    kfree(content);
    return result;
}

static int64_t stat_read(vnode_t *vnode, void *buffer, uint64_t offset, uint64_t length) {
    (void)vnode;
    return generated_read(stat_text, buffer, offset, length);
}

static int64_t uptime_read(vnode_t *vnode, void *buffer, uint64_t offset, uint64_t length) {
    (void)vnode;
    return generated_read(uptime_text, buffer, offset, length);
}

static vnode_ops_t stat_operations = { .read = stat_read };
static vnode_ops_t uptime_operations = { .read = uptime_read };

void system_statistics_initialize(vnode_t *proc_directory) {
    ramfs_create_node(proc_directory, "stat", VFS_TYPE_REG, &stat_operations, NULL);
    ramfs_create_node(proc_directory, "uptime", VFS_TYPE_REG, &uptime_operations, NULL);
}
