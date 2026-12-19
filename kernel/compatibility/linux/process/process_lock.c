/* kernel/compatibility/linux/process/process_lock.c — the process lock and the teardown it defers (see docs/kernel/scheduler.md, "Process lock"). */
#include "process_lock.h"
#include "task.h"
#include "lib/locks/recursive_lock.h"

static recursive_lock_t  process_mutex = RECURSIVE_LOCK_INITIALIZER;
static linux_process_t  *destroy_first;   /* linked through next_in_table: a process leaves the table before its last reference */

void process_lock_acquire(void) { recursive_lock_acquire(&process_mutex); }

void process_lock_defer_destroy(linux_process_t *process) {
    process->next_in_table = destroy_first;
    destroy_first = process;
}

/* The teardown takes locks ranked before this one, so it runs once the outermost level is released. */
void process_lock_release(void) {
    linux_process_t *destroyed = NULL;
    if (process_mutex.depth == 1) {
        destroyed = destroy_first;
        destroy_first = NULL;
    }
    recursive_lock_release(&process_mutex);
    while (destroyed) {
        linux_process_t *next = destroyed->next_in_table;
        linux_process_destroy(destroyed);
        destroyed = next;
    }
}
