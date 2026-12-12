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

// Forward declarations
struct process;
struct linux_process;
struct linux_thread;

// ── Thread Control Block ──────────────────────────────────────────────────────

typedef struct thread {
    uint64_t        tid;
    thread_state_t  state;
    thread_ctx_t    ctx;
    uint8_t        *kernel_stack;    // points to TOP of the kernel stack
    uint8_t        *fpu_state;       // 512-byte FXSAVE area at the bottom of the kernel stack
    uint64_t        fs_base;         // user FS base (TLS), loaded on every switch
    uint64_t        gs_base;         // user GS base (Wine keeps the TEB there), lives in MSR_KERNEL_GS_BASE while in the kernel
    uint64_t        wake_tick;       // tick_count deadline of a timed sched_block_current(), 0 = none
    struct process *process;
    struct thread  *next;            // scheduler run-queue link
    struct thread  *wait_next;       // wait-queue link while THREAD_BLOCKED
    struct thread  *process_next;    // next thread of the same process
    struct thread  *sleep_next;      // timed-sleep list link (sched.c)
    struct linux_thread *linux_thread; // Linux personality state, NULL for other personalities

    // Initial user-space entry point – used once on first dispatch, then zeroed.
    uint64_t        user_rip;
    uint64_t        user_rsp;
} thread_t;

// ── Process Control Block ─────────────────────────────────────────────────────

typedef struct process {
    uint64_t        pid;
    volatile int    zombie;          // set by thread_exit()
    int             exit_code;
    personality_t   personality;
    pagemap_t      *pagemap;
    thread_t       *threads;         // thread list (linked by process_next)
    struct process *next;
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
thread_t  *thread_create(process_t *proc, void (*entry)(void));
void       thread_destroy(thread_t *thread);   // frees the TCB and kernel stack of a dead thread
void       thread_exit(void);
