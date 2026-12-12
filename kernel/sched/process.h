#pragma once
#include <stdint.h>
#include <stddef.h>
#include "../../kernel/mm/vmm.h"

// ── Personality ───────────────────────────────────────────────────────────────

typedef enum {
    PERSONALITY_KERNEL  = 0, // kernel threads
    PERSONALITY_LINUX   = 1, // ELF / Linux ABI
    PERSONALITY_WINDOWS = 2, // PE  / NT   ABI
    PERSONALITY_MACOS   = 3, // Mach-O / Mach+BSD ABI
} personality_t;

// ── Thread context (callee-saved + RSP) ──────────────────────────────────────

typedef struct {
    uint64_t rbx, rbp, r12, r13, r14, r15;
    uint64_t rsp;   // stack pointer at last context switch
} thread_ctx_t;

// ── Thread state ──────────────────────────────────────────────────────────────

typedef enum {
    THREAD_READY   = 0,
    THREAD_RUNNING = 1,
    THREAD_BLOCKED = 2,
    THREAD_DEAD    = 3,
} thread_state_t;

// Forward declaration
struct process;

// ── Thread Control Block ──────────────────────────────────────────────────────

typedef struct thread {
    uint64_t        tid;
    thread_state_t  state;
    thread_ctx_t    ctx;
    uint8_t        *kernel_stack;    // points to TOP of the kernel stack page
    struct process *process;
    struct thread  *next;            // scheduler run-queue link
    struct thread  *wait_next;       // wait-queue link while THREAD_BLOCKED

    // Initial user-space entry point – used once on first dispatch, then zeroed.
    // Zero means this is a kernel thread (no user-space entry).
    uint64_t        user_rip;
    uint64_t        user_rsp;
    uint64_t        user_rflags;   // used by fork child trampoline (0 = use 0x202)

    // Per-thread save slot for per_cpu_data.user_rsp.
    // syscall_entry stores the user RSP into per_cpu_data.user_rsp (a single
    // global), so when sched_yield() is called from inside a syscall handler,
    // the next thread's syscall will overwrite that slot.  do_switch() saves
    // the outgoing thread's copy here and restores the incoming thread's copy.
    uint64_t        saved_user_rsp;
} thread_t;

// ── Process Control Block ─────────────────────────────────────────────────────

typedef struct process {
    uint64_t        pid;
    uint64_t        parent_pid;      // 0 if no parent
    volatile int    zombie;          // set by thread_exit(); waitpid() clears it
    int             exit_code;       // set by sys_exit() before thread_exit()
    personality_t   personality;
    pagemap_t      *pagemap;
    int             shared_pagemap;  // 1 = pagemap is shared with parent (vfork)
    thread_t       *threads;         // thread list
    struct process *next;
    uint64_t        capabilities;    // granted capability bitmask (cap_t)

    union {
        struct {
            uint32_t uid, gid;
            uint64_t signal_mask;
            // Heap management
            uint64_t brk_start;      // base of heap (set by ELF loader)
            uint64_t brk_current;    // current program break
            // Anonymous mmap allocator – grows downward from this address
            uint64_t mmap_next;
            // File descriptor table (fd_table_t *)
            void    *fdt;
        } linux;
        struct {
            void    *handle_table;   // handle_table_t* – NT HANDLE table
            void    *token;          // security token (Phase 5)
            uint64_t image_base;     // loaded PE ImageBase
            uint32_t exit_status;    // process exit code
        } windows;
        struct {
            uint64_t mmap_next;      // anonymous mmap allocator (downward)
            void    *fdt;            // fd_table_t* (reuse Linux fd table)
        } macos;
    } pdata;
} process_t;

// ── API ───────────────────────────────────────────────────────────────────────

process_t *process_create(personality_t personality);
/* process_fork: create a child process sharing the parent's pagemap (vfork).
 * Copies pdata.linux + fd_table. Returns NULL on OOM. */
process_t *process_fork(process_t *parent);
thread_t  *thread_create(process_t *proc, void (*entry)(void));
thread_t  *thread_create_with_stack(process_t *proc, void (*entry)(void), uint64_t stack_pages);
void       thread_exit(void);
