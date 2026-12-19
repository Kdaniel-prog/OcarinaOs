/* kernel/compatibility/linux/memory/reclaim/memory_reclaim.c — reclaim scanning over Linux address spaces, one process after another. */
#include "memory_reclaim.h"
#include "compatibility/linux/process/task.h"
#include "compatibility/linux/process/process_lock.h"
#include "compatibility/linux/cgroup/cgroup.h"
#include "mm/reclaim/reclaim.h"

static int32_t scan_cursor;   /* atomic: pid of the last process scanned; it may have exited meanwhile */

/* A walk over the processes by ascending PID that may wrap once to the lowest PID. */
typedef struct {
    int32_t pid;        /* the process the walk stands on */
    int32_t stop;       /* after the wrap, the walk ends past this pid */
    int     wrapped;
    int     ended;
} process_walk_t;

/* The address space of the next process in group (NULL = any), referenced, or NULL. The process lock keeps the table and
   the space pointer; the cgroup lock, taken first (lock order), keeps process->cgroup. */
static address_space_t *walk_next_space(process_walk_t *walk, const struct cgroup *group) {
    if (group) cgroup_lock_acquire();
    process_lock_acquire();
    address_space_t *space = NULL;
    linux_process_t *process = linux_process_after(walk->pid);
    if (!process && !walk->wrapped) {
        walk->wrapped = 1;
        process = linux_process_after(0);
    }
    walk->ended = !process || (walk->wrapped && linux_pid(process) > walk->stop);
    if (!walk->ended) {
        walk->pid = linux_pid(process);
        if (!group || cgroup_process_within(process, group)) space = linux_process_address_space_hold(process);
    }
    process_lock_release();
    if (group) cgroup_lock_release();
    return space;
}

/* Every direct reclaimer and the reclaim thread may scan at once: each walk holds the space it scans by a reference, and
   the space lock is only try-locked (docs/kernel/memory.md, "Reclaim"). */
static void linux_address_spaces_scan(reclaim_scan_t *scan) {
    const struct cgroup *group = scan->scope ? scan->scope->group : NULL;
    int32_t start = __atomic_load_n(&scan_cursor, __ATOMIC_RELAXED);
    process_walk_t walk = { .pid = start, .stop = start };
    while (scan->scanned < scan->budget && scan->freed + scan->unmapped < scan->target) {
        address_space_t *space = walk_next_space(&walk, group);
        if (walk.ended) break;
        if (!space) continue;
        address_space_reclaim(space, scan);
        address_space_release(space);
    }
    __atomic_store_n(&scan_cursor, walk.pid, __ATOMIC_RELAXED);
}

/* swapoff: swap-in may sleep, so each process's space is held by a reference while its pages come back. */
int linux_swap_in_area(uint32_t area) {
    process_walk_t walk = { .pid = 0, .stop = INT32_MAX, .wrapped = 1 };   /* one pass, no wrap */
    for (;;) {
        address_space_t *space = walk_next_space(&walk, NULL);
        if (walk.ended) return 0;
        if (!space) continue;
        int result = address_space_swap_in_area(space, area);
        address_space_release(space);
        if (result < 0) return result;
    }
}

void linux_memory_reclaim_initialize(void) {
    reclaim_set_scanner(linux_address_spaces_scan);
}
