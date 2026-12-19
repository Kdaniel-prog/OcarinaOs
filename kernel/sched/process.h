#pragma once
#include <stdint.h>
#include <stddef.h>
#include "mm/virtual/vmm.h"
#include "lib/data_structures/balanced_tree.h"
#include "timer.h"

/* Kernel stack: 16 KiB, the bottom 512 bytes hold the thread's FXSAVE area. */
#define KERNEL_STACK_PAGES 4
#define KERNEL_STACK_SIZE  (KERNEL_STACK_PAGES * 4096ULL)

// ── Personality ───────────────────────────────────────────────────────────────

typedef enum {
    PERSONALITY_KERNEL  = 0, // kernel threads
    PERSONALITY_LINUX   = 1, // ELF / Linux ABI
    PERSONALITY_WINDOWS = 2, // PE  / NT   ABI
    PERSONALITY_MACOS   = 3, // Mach-O / Mach+BSD ABI
    PERSONALITY_COUNT
} personality_t;

#define PROCESS_EXIT_STATUS_FAULT 139   // 128 + SIGSEGV: what a shell reports for a crashed program

#define THREAD_FPU_STATE_SIZE 512   // FXSAVE area

// ── Thread state ──────────────────────────────────────────────────────────────

typedef enum {
    THREAD_READY   = 0,
    THREAD_RUNNING = 1,
    THREAD_BLOCKED = 2,
    THREAD_DEAD    = 3,
} thread_state_t;

// Forward declarations
struct process;
struct linux_process;
struct linux_thread;
struct handle_table;
struct sched_group;
struct sched_queue;

// A thread, or a cgroup's stand-in on one CPU, in the EEVDF tree of its parent queue (Linux sched_entity).
typedef struct sched_entity {
    balanced_tree_node_t node;            // in queue->ready while runnable, running included
    int64_t         vruntime;             // virtual runtime (nanoseconds scaled by NICE_0_WEIGHT / weight)
    int64_t         virtual_deadline;
    int64_t         subtree_minimum_vruntime;
    int64_t         lag;                  // saved when the entity leaves its queue
    uint32_t        weight;
    uint32_t        queued;
    struct sched_queue *queue;            // where it is queued
    struct sched_queue *owned;            // a group entity's own queue on this CPU; NULL for a thread
} sched_entity_t;

// ── Thread Control Block ──────────────────────────────────────────────────────

typedef struct thread {
    uint64_t        tid;
    volatile thread_state_t state;
    uint64_t        saved_stack_pointer; // context_switch keeps RFLAGS and callee-saved registers below it
    uint8_t        *kernel_stack;    // points to TOP of the kernel stack (kernel/mm/virtual/kernel_stack.c)
    uint64_t        fs_base;         // user FS base (TLS), loaded on every switch
    uint64_t        gs_base;         // user GS base (Wine keeps the TEB there), in MSR_KERNEL_GS_BASE while in the kernel
    struct process *process;
    struct thread  *finished_next;   // finished-thread list, after the last switch away (sched.c)
    struct thread  *process_next;    // next thread of the same process
    struct thread  *identifier_next; // thread-ID hash chain (process.c)
    struct linux_thread *linux_thread; // Linux personality state, NULL for other personalities
    void           *linux_compatibility_task; // Linux driver shim: the task_struct this thread runs Linux code as

    // Initial user-space entry point – used once on first dispatch, then zeroed.
    uint64_t        user_rip;
    uint64_t        user_rsp;

    // Scheduling state, see docs/kernel/scheduler.md (owned by kernel/sched/sched.c).
    volatile uint32_t cpu;                // run queue the thread belongs to
    volatile uint32_t on_cpu;             // running or still being switched away from
    volatile uint32_t wakeup_pending;     // a wake-up arrived; the next block returns at once
    uint32_t        migrate_after_switch; // runnable but not allowed on the CPU it ran on
    int32_t         nice;
    uint64_t        affinity_mask;        // bit n = may run on CPU n, as set by sched_setaffinity
    uint64_t        cpuset_mask;          // the CPUs the thread's cpuset allows; it runs where both masks agree
    sched_entity_t  entity;               // queued while runnable (READY or RUNNING)
    uint32_t        pressure_flags;       // PRESSURE_TASK_* states counted in its groups (pressure.c)
    uint64_t        execution_start;      // system_timer_cpu_clock() when the current run started
    uint64_t        runtime_nanoseconds;  // total CPU time
    uint64_t        voluntary_switches;   // switched away because it blocked, yielded or died
    uint64_t        involuntary_switches; // switched away while still runnable (preempted)
    struct sched_group *group;            // CPU group (cgroup cpu controller), NULL for kernel threads
    uint64_t        throttle_deadline;    // its group ran out of cpu.max quota: sleep until then on the way to user mode
    timer_event_t   sleep_timer;          // deadline of sched_block_current
    uint32_t        kernel_lock_depth;
    struct thread  *kernel_lock_next;
    uint8_t         starts_without_kernel_lock; // user threads: sched_thread_start skips the kernel lock
    uint8_t         fpu_state[THREAD_FPU_STATE_SIZE] __attribute__((aligned(16)));   // FXSAVE area
} thread_t;

// ── Process Control Block ─────────────────────────────────────────────────────

typedef struct process {
    uint64_t        pid;
    int             exit_code;
    personality_t   personality;
    pagemap_t      *pagemap;
    thread_t       *threads;         // thread list (linked by process_next)
    struct process *next;
    struct process *identifier_next; // process-ID hash chain (process.c)

    union {
        struct linux_process *linux; // kernel/compatibility/linux/process/task.h
        struct {
            struct handle_table *handle_table; // kernel/compatibility/windows/handle.h, created by the first open
        } windows;
    } pdata;
} process_t;

// ── API ───────────────────────────────────────────────────────────────────────

process_t *process_create(personality_t personality);
/* The process with PID 1 (/sbin/init); called once at boot. */
process_t *process_create_init(personality_t personality);
/* The one process teardown for every personality: release hook, user pages and page tables, PCB. No thread is left. */
void       process_release(process_t *process);
/* Removes process from the PID lookup; process_release then skips that step. */
void       process_unpublish(process_t *process);
/* Personality state that process_release frees first (the NT handle table). */
void       process_set_release_hook(personality_t personality, void (*hook)(process_t *process));
/* Ends the calling thread of a single-threaded NT or Mach process; the reaper then releases the process. */
void       process_exit_current(int exit_code) __attribute__((noreturn));
thread_t  *thread_create(process_t *proc, void (*entry)(void));
/* thread_create in two steps: thread_attach links the thread into its process and gives it its TID. */
thread_t  *thread_allocate(process_t *process, void (*entry)(void));
void       thread_attach(thread_t *thread);
void       thread_destroy(thread_t *thread);   // frees the TCB and kernel stack of a dead thread
/* Frees a finished thread of a kernel, NT or Mach process; the last one takes the process along (process_release). */
void       thread_release_finished(thread_t *thread);
void       thread_exit(void) __attribute__((noreturn));
/* Hashed lookups, O(1) on average; the caller checks state and personality. */
process_t *process_find_by_id(uint64_t pid);
thread_t  *thread_find_by_id(uint64_t tid);
