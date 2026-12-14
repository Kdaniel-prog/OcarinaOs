/* kernel/linux/memory_reclaim.c — reclaim scanning over Linux address spaces, one process after another. */
#include "memory_reclaim.h"
#include "task.h"
#include "../../kernel/mm/reclaim.h"

static int32_t scan_cursor;   /* pid of the next process to scan; it may have exited meanwhile */

/* Runs under the kernel lock (reclaim thread or direct reclaim), so the process table and the region trees are stable. */
static void linux_address_spaces_scan(reclaim_scan_t *scan) {
    linux_process_t *first = linux_process_find(scan_cursor);
    if (!first) first = linux_process_table();
    linux_process_t *process = first;
    while (process && scan->scanned < scan->budget && scan->freed + scan->unmapped < scan->target) {
        if (process->address_space && !process->zombie) address_space_reclaim(process->address_space, scan);
        process = process->next_in_table ? process->next_in_table : linux_process_table();
        if (process == first) break;
    }
    scan_cursor = process ? linux_pid(process) : 0;
}

void linux_memory_reclaim_initialize(void) {
    reclaim_set_scanner(linux_address_spaces_scan);
}
