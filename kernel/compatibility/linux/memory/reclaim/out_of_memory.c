/* kernel/compatibility/linux/memory/reclaim/out_of_memory.c — the OOM killer: kills the process with the highest oom_score (see docs/kernel/memory.md). */
#include "out_of_memory.h"
#include "compatibility/linux/process/task.h"
#include "compatibility/linux/process/process_lock.h"
#include "compatibility/linux/cgroup/cgroup.h"
#include "mm/physical/pmm.h"
#include "mm/reclaim/reclaim.h"
#include "mm/reclaim/pressure.h"
#include "mm/reclaim/swap/swap.h"
#include "hal/platform/serial.h"
#include "hal/platform/time/system_timer.h"
#include "sched/sched.h"

#define OOM_SCORE_SCALE     1000
#define VICTIM_WAIT_TICKS   100      /* 1 s: a victim that cannot exit by then is given up and another one chosen */
#define KILOBYTES_PER_PAGE  4
#define BYTES_PER_KILOBYTE  1024

static int32_t      victim_pid;    /* chosen under the cgroup and process locks; atomic for the waiters and the exit */
static uint64_t     kill_count;    /* atomic */

static uint64_t total_pages(void) { return pmm_total_pages() + swap_total_pages(); }
static wait_queue_t victim_wait = WAIT_QUEUE_INITIALIZER;

/* Linux oom_badness: resident, swapped and page-table pages, moved by oom_score_adj per mille of RAM + swap; 0 = never.
   Under the process lock, which keeps the address space attached (execve and exit swap it under it). */
static uint64_t badness(linux_process_t *process, address_space_usage_t *usage) {
    if (!process->address_space || process->zombie || process->oom_score_adjust == OOM_SCORE_ADJUST_MINIMUM) return 0;
    address_space_usage(process->address_space, usage);
    int64_t points = (int64_t)(usage->resident_pages + usage->swapped_pages + usage->page_table_pages) +
                     process->oom_score_adjust * (int64_t)total_pages() / OOM_SCORE_ADJUST_MAXIMUM;
    return points > 0 ? (uint64_t)points : 1;
}

int64_t linux_out_of_memory_score(linux_process_t *process) {
    address_space_usage_t usage;
    process_lock_acquire();
    uint64_t points = badness(process, &usage);
    process_lock_release();
    return points ? (int64_t)(OOM_SCORE_SCALE + points * OOM_SCORE_SCALE / total_pages()) : 0;
}

static void victim_report(linux_process_t *victim, const address_space_usage_t *usage) {
    serial_puts("[OOM] Out of memory: killed process ");
    serial_put_decimal((uint64_t)linux_pid(victim));
    serial_puts(" (");
    serial_puts(victim->command_name);
    serial_puts("), total-vm ");
    serial_put_decimal(victim->address_space->total_bytes / BYTES_PER_KILOBYTE);
    serial_puts(" kB, rss ");
    serial_put_decimal(usage->resident_pages * KILOBYTES_PER_PAGE);
    serial_puts(" kB, swap ");
    serial_put_decimal(usage->swapped_pages * KILOBYTES_PER_PAGE);
    serial_puts(" kB\n");
}

static void victim_kill(linux_process_t *victim) {
    __atomic_add_fetch(&kill_count, 1, __ATOMIC_RELAXED);
    cgroup_memory_oom_kill_event(victim);
    signal_information_t information = { .code = SI_KERNEL };
    signal_send_process(victim, SIGKILL, &information);
}

/* memory.oom.group: the victim dies with every other process of its group (the one the limit applies to, or below it). */
static void group_kill(struct cgroup *group, linux_process_t *victim) {
    for (linux_process_t *process = linux_process_table(); process; process = process->next_in_table)
        if (process != victim && !process->zombie && process->address_space && cgroup_process_within(process, group)) victim_kill(process);
}

/* The process with the highest badness (inside group, or anywhere for NULL) gets SIGKILL; its memory comes back when its
   address space is released. Under the cgroup lock (scope, memory.oom.group, events) and the process lock (the table). */
static int victim_choose(struct cgroup *group) {
    linux_process_t *victim = NULL;
    address_space_usage_t usage, victim_usage = { 0 };
    uint64_t highest = 0;
    for (linux_process_t *process = linux_process_table(); process; process = process->next_in_table) {
        if (group && !cgroup_process_within(process, group)) continue;
        uint64_t points = badness(process, &usage);
        if (points <= highest) continue;
        highest = points;
        victim = process;
        victim_usage = usage;
    }
    if (!victim) return 0;
    victim_report(victim, &victim_usage);
    __atomic_store_n(&victim_pid, linux_pid(victim), __ATOMIC_RELEASE);
    victim_kill(victim);
    struct cgroup *kill_group = cgroup_memory_oom_group(victim, group);
    if (kill_group) group_kill(kill_group, victim);
    return 1;
}

static int victim_gone(void *context) {
    return __atomic_load_n(&victim_pid, __ATOMIC_ACQUIRE) != *(const int32_t *)context;
}

/* One victim at a time: allocations that fail meanwhile wait for the same one (Linux oom_lock). */
static int32_t victim_find(struct cgroup *group) {
    cgroup_lock_acquire();
    process_lock_acquire();
    int32_t victim = __atomic_load_n(&victim_pid, __ATOMIC_ACQUIRE);
    if (!victim && victim_choose(group)) victim = __atomic_load_n(&victim_pid, __ATOMIC_ACQUIRE);
    process_lock_release();
    cgroup_lock_release();   /* sends the memory.events notifications */
    return victim;
}

/* An allocation failed after reclaim (in group, for a memory cgroup): 1 when a victim's memory was (or may have been) freed, so the caller retries. */
static int out_of_memory_in(struct cgroup *group) {
    int32_t victim = victim_find(group);
    if (!victim) return 0;
    linux_process_t *current = linux_current_process();
    if (current && linux_pid(current) == victim) return 0;   /* the victim fails and dies on its way out */
    pressure_stall_begin();
    int freed = wait_queue_wait_timeout(&victim_wait, victim_gone, &victim, tick_count + VICTIM_WAIT_TICKS);
    pressure_stall_end();
    if (!freed) __atomic_compare_exchange_n(&victim_pid, &victim, 0, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);   /* given up */
    return 1;
}

static int linux_out_of_memory(void) { return out_of_memory_in(NULL); }

int linux_out_of_memory_group(struct cgroup *group) { return out_of_memory_in(group); }

void linux_out_of_memory_address_space_released(linux_process_t *process) {
    int32_t victim = linux_pid(process);
    if (!__atomic_compare_exchange_n(&victim_pid, &victim, 0, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return;
    wait_queue_wake_all(&victim_wait);
}

uint64_t linux_out_of_memory_kill_count(void) { return __atomic_load_n(&kill_count, __ATOMIC_RELAXED); }

void linux_out_of_memory_initialize(void) {
    reclaim_set_out_of_memory_handler(linux_out_of_memory);
}
