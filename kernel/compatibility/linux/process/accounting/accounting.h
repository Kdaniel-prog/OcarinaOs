/* kernel/compatibility/linux/process/accounting/accounting.h — per-thread and per-process CPU time, faults and switches for getrusage, times and /proc (see docs/kernel/linux-abi.md, "Accounting"). */
#pragma once
#include <stdint.h>

struct linux_process;
struct linux_thread;
struct address_space;

typedef struct accounting_totals {
    uint64_t user_nanoseconds;
    uint64_t system_nanoseconds;
    uint64_t minor_faults;
    uint64_t major_faults;            /* swap-ins; a page cache miss is not reported to the fault path */
    uint64_t voluntary_switches;
    uint64_t involuntary_switches;
} accounting_totals_t;

/* The timing state of one thread; user + system always equals its CPU time. */
typedef struct thread_accounting {
    uint64_t user_nanoseconds, system_nanoseconds;
    uint64_t mode_start;              /* CPU time of the thread when the current mode began */
    uint64_t minor_faults, major_faults;
    int      in_user_mode;
} thread_accounting_t;

/* A thread enters the kernel (syscall, exception) or returns to user mode; each charges the run that just ended. */
void accounting_kernel_enter(struct linux_thread *thread);
void accounting_user_return(struct linux_thread *thread);
/* A page fault was resolved for thread; swap_ins is the change of the space's swap-in counter. */
void accounting_fault(struct linux_thread *thread, uint64_t swap_ins);

/* RLIMIT_CPU of process against the CPU seconds of all its threads; a soft limit is cheap to skip when it is infinite. */
enum { CPU_LIMIT_NONE, CPU_LIMIT_SOFT, CPU_LIMIT_HARD };
int accounting_cpu_limit_state(const struct linux_process *process);

/* Totals including the run in progress. */
void accounting_thread(const struct linux_thread *thread, accounting_totals_t *totals);
/* Every thread of process, the ones that already exited and the space's counters included. */
void accounting_process(const struct linux_process *process, accounting_totals_t *totals);
void accounting_totals_add(accounting_totals_t *total, const accounting_totals_t *addition);
/* Peak resident set of process in pages: the high-water mark of its past spaces or its current size. */
uint64_t accounting_peak_resident_pages(const struct linux_process *process);

/* The reaper frees thread: its counters move into the process (exited_threads). */
void accounting_thread_released(struct linux_process *process, struct linux_thread *thread);
/* A space is replaced (execve) or freed: its high-water mark is remembered. */
void accounting_space_detached(struct linux_process *process, struct address_space *space);
/* wait4 reaps child: its totals and its own children's join the parent's children totals. */
void accounting_child_reaped(struct linux_process *parent, struct linux_process *child);

/* Converts nanoseconds to clock ticks of USER_HZ. */
uint64_t accounting_clock_ticks(uint64_t nanoseconds);
