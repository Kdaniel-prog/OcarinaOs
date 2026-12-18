/* kernel/compatibility/linux/process/accounting/accounting.c — CPU time, faults and switches per thread and process; see docs/kernel/linux-abi.md ("Accounting"). */
#include "accounting.h"
#include "compatibility/linux/process/task.h"
#include "sched/sched.h"

static uint64_t maximum(uint64_t first, uint64_t second) { return first > second ? first : second; }

/* The CPU time of thread now: the running slice is included when thread is the caller. */
static uint64_t thread_runtime(const linux_thread_t *thread) { return sched_thread_runtime(thread->thread); }

static void mode_change(linux_thread_t *thread, int to_user) {
    thread_accounting_t *accounting = &thread->accounting;
    if (accounting->in_user_mode == to_user) return;
    uint64_t now = thread_runtime(thread);
    uint64_t elapsed = now - accounting->mode_start;
    accounting->mode_start = now;
    accounting->in_user_mode = to_user;
    if (to_user) {
        accounting->system_nanoseconds += elapsed;
    } else {
        accounting->user_nanoseconds += elapsed;
        sched_charge_user_time(elapsed);
    }
}

void accounting_kernel_enter(linux_thread_t *thread) { mode_change(thread, 0); }
void accounting_user_return(linux_thread_t *thread) { mode_change(thread, 1); }

void accounting_fault(linux_thread_t *thread, uint64_t swap_ins) {
    if (swap_ins) thread->accounting.major_faults++;
    else thread->accounting.minor_faults++;
}

void accounting_totals_add(accounting_totals_t *total, const accounting_totals_t *addition) {
    total->user_nanoseconds      += addition->user_nanoseconds;
    total->system_nanoseconds    += addition->system_nanoseconds;
    total->minor_faults          += addition->minor_faults;
    total->major_faults          += addition->major_faults;
    total->voluntary_switches    += addition->voluntary_switches;
    total->involuntary_switches  += addition->involuntary_switches;
}

void accounting_thread(const linux_thread_t *thread, accounting_totals_t *totals) {
    const thread_accounting_t *accounting = &thread->accounting;
    uint64_t running = thread_runtime(thread) - accounting->mode_start;
    totals->user_nanoseconds     = accounting->user_nanoseconds + (accounting->in_user_mode ? running : 0);
    totals->system_nanoseconds   = accounting->system_nanoseconds + (accounting->in_user_mode ? 0 : running);
    totals->minor_faults         = accounting->minor_faults;
    totals->major_faults         = accounting->major_faults;
    totals->voluntary_switches   = thread->thread->voluntary_switches;
    totals->involuntary_switches = thread->thread->involuntary_switches;
}

void accounting_process(const linux_process_t *process, accounting_totals_t *totals) {
    *totals = process->exited_threads;
    for (const thread_t *thread = process->process->threads; thread; thread = thread->process_next) {
        if (!thread->linux_thread) continue;
        accounting_totals_t thread_totals;
        accounting_thread(thread->linux_thread, &thread_totals);
        accounting_totals_add(totals, &thread_totals);
    }
}

static int limit_reached(const struct rlimit *limit, uint64_t seconds) { return limit->rlim_cur != RLIM_INFINITY && seconds >= limit->rlim_cur; }

int accounting_cpu_limit_state(const linux_process_t *process) {
    const struct rlimit *limit = &process->resource_limits[RLIMIT_CPU];
    if (limit->rlim_cur == RLIM_INFINITY) return CPU_LIMIT_NONE;
    accounting_totals_t totals;
    accounting_process(process, &totals);
    uint64_t seconds = (totals.user_nanoseconds + totals.system_nanoseconds) / 1000000000ULL;
    if (limit->rlim_max != RLIM_INFINITY && seconds >= limit->rlim_max) return CPU_LIMIT_HARD;
    return limit_reached(limit, seconds) ? CPU_LIMIT_SOFT : CPU_LIMIT_NONE;
}

void accounting_thread_released(linux_process_t *process, linux_thread_t *thread) {
    accounting_totals_t totals;
    accounting_thread(thread, &totals);
    accounting_totals_add(&process->exited_threads, &totals);
}

uint64_t accounting_peak_resident_pages(const linux_process_t *process) {
    uint64_t peak = process->peak_resident_pages;
    if (!process->address_space) return peak;
    address_space_note_high_water(process->address_space);
    return maximum(peak, process->address_space->resident_high_water);
}

void accounting_space_detached(linux_process_t *process, address_space_t *space) {
    address_space_note_high_water(space);
    process->peak_resident_pages = maximum(process->peak_resident_pages, space->resident_high_water);
}

void accounting_child_reaped(linux_process_t *parent, linux_process_t *child) {
    accounting_totals_t totals;
    accounting_process(child, &totals);
    accounting_totals_add(&totals, &child->children);
    accounting_totals_add(&parent->children, &totals);
    parent->children_peak_resident_pages = maximum(parent->children_peak_resident_pages,
        maximum(accounting_peak_resident_pages(child), child->children_peak_resident_pages));
}

uint64_t accounting_clock_ticks(uint64_t nanoseconds) {
    return nanoseconds / (1000000000ULL / USER_HZ);
}
