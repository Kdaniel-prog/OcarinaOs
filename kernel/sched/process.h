#pragma once
#include <stdint.h>
#include <stddef.h>
#include "../../kernel/mm/vmm.h"
#include "balanced_tree.h"
#include "timer.h"

// ── Personality ───────────────────────────────────────────────────────────────

typedef enum {
    PERSONALITY_KERNEL  = 0, // kernel threads
    PERSONALITY_LINUX   = 1, // ELF / Linux ABI
    PERSONALITY_WINDOWS = 2, // PE  / NT   ABI
    PERSONALITY_MACOS   = 3, // Mach-O / Mach+BSD ABI
} personality_t;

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

// ── Thread Control Block ──────────────────────────────────────────────────────

typedef struct thread {
    uint64_t        tid;
    volatile thread_state_t state;
    uint64_t        saved_stack_pointer; // context_switch keeps RFLAGS and callee-saved registers below it
    uint8_t        *kernel_stack;    // points to TOP of the kernel stack (kernel/mm/kernel_stack.c)
    uint64_t        fs_base;         // user FS base (TLS), loaded on every switch
    struct process *process;
    struct thread  *finished_next;   // finished-thread list, after the last switch away (sched.c)
    struct thread  *process_next;    // next thread of the same process
    struct thread  *identifier_next; // thread-ID hash chain (process.c)
    struct linux_thread *linux_thread; // Linux personality state, NULL for other personalities
    void           *linux_compatibility_task; // Linux driver shim: the task_struct this thread runs Linux code as

    // Initial user-space entry point – used once on first dispatch, then zeroed.
    uint64_t        user_rip;
    uint64_t        user_rsp;

    // Scheduling state, see docs/scheduler.md (owned by kernel/sched/sched.c).
    volatile uint32_t cpu;                // run queue the thread belongs to
    volatile uint32_t on_cpu;             // running or still being switched away from
    volatile uint32_t wakeup_pending;     // a wake-up arrived; the next block returns at once
    uint32_t        queued;               // in a run queue's ready tree
    uint32_t        migrate_after_switch; // runnable but not allowed on the CPU it ran on
    int32_t         nice;
    uint32_t        weight;
    uint64_t        affinity_mask;        // bit n = may run on CPU n
    int64_t         vruntime;             // virtual runtime (nanoseconds scaled by NICE_0_WEIGHT / weight)
    int64_t         virtual_deadline;
    int64_t         subtree_minimum_vruntime;
    int64_t         lag;                  // saved when the thread leaves a run queue
    uint64_t        execution_start;      // monotonic time the current run started
    uint64_t        runtime_nanoseconds;  // total CPU time
    balanced_tree_node_t run_queue_node;
    timer_event_t   sleep_timer;          // deadline of sched_block_current
    uint32_t        kernel_lock_depth;
    struct thread  *kernel_lock_next;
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
    uint64_t        capabilities;    // granted capability bitmask (cap_t)

    union {
        struct linux_process *linux; // kernel/linux/task.h
        struct {
            void    *handle_table;   // handle_table_t* – NT HANDLE table
            void    *token;          // security token (Phase 5)
            uint64_t image_base;     // loaded PE ImageBase
            uint32_t exit_status;    // process exit code
        } windows;
        struct {
            uint64_t mmap_next;      // anonymous mmap allocator (downward)
        } macos;
    } pdata;
} process_t;

// ── API ───────────────────────────────────────────────────────────────────────

process_t *process_create(personality_t personality);
void       process_destroy(process_t *process);  // frees the PCB (not the pagemap); its threads are already gone
thread_t  *thread_create(process_t *proc, void (*entry)(void));
void       thread_destroy(thread_t *thread);   // frees the TCB and kernel stack of a dead thread
/* Frees a finished non-Linux thread; the last thread of a kernel process frees the process and its page map. */
void       thread_release_finished(thread_t *thread);
void       thread_exit(void) __attribute__((noreturn));
/* Hashed lookups, O(1) on average; the caller checks state and personality. */
process_t *process_find_by_id(uint64_t pid);
thread_t  *thread_find_by_id(uint64_t tid);
