/* kernel/compatibility/linux/memory/reclaim/memory_reclaim.c — reclaim scanning over Linux address spaces, one process after another. */
#include "memory_reclaim.h"
#include "compatibility/linux/process/task.h"
#include "compatibility/linux/cgroup/cgroup.h"
#include "mm/reclaim/reclaim.h"

static int32_t scan_cursor;   /* pid of the next process to scan; it may have exited meanwhile */

/* Runs under the kernel lock (reclaim thread or direct reclaim), so the process table and the region trees are stable. */
static void linux_address_spaces_scan(reclaim_scan_t *scan) {
    linux_process_t *first = linux_process_find(scan_cursor);
    if (!first) first = linux_process_table();
    linux_process_t *process = first;
    while (process && scan->scanned < scan->budget && scan->freed + scan->unmapped < scan->target) {
        int in_scope = !scan->scope || !scan->scope->group || cgroup_process_within(process, scan->scope->group);
        if (in_scope && process->address_space && !process->zombie) address_space_reclaim(process->address_space, scan);
        process = process->next_in_table ? process->next_in_table : linux_process_table();
        if (process == first) break;
    }
    scan_cursor = process ? linux_pid(process) : 0;
}

/* Swap-in may sleep and the process may exit meanwhile: then the walk starts again from the first process. */
int linux_swap_in_area(uint32_t area) {
    for (linux_process_t *process = linux_process_table(); process; ) {
        int32_t pid = linux_pid(process);
        address_space_t *space = process->zombie ? NULL : process->address_space;
        int result = 0;
        if (space) {
            space->reference_count++;
            result = address_space_swap_in_area(space, area);
            address_space_release(space);
        }
        if (result < 0) return result;
        process = linux_process_find(pid);
        process = process ? process->next_in_table : linux_process_table();
    }
    return 0;
}

void linux_memory_reclaim_initialize(void) {
    reclaim_set_scanner(linux_address_spaces_scan);
}
