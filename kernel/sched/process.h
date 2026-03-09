#pragma once
#include <stdint.h>
#include <stddef.h>
#include "../../kernel/mm/vmm.h"

// ── Personality ──────────────────────────────────────────────────────────────

typedef enum {
    PERSONALITY_KERNEL  = 0, // kernel threads
    PERSONALITY_LINUX   = 1, // ELF / Linux ABI
    PERSONALITY_WINDOWS = 2, // PE  / NT   ABI
} personality_t;

// ── Thread context (callee-saved + RSP) ─────────────────────────────────────

typedef struct {
    uint64_t rbx, rbp, r12, r13, r14, r15;
    uint64_t rsp;   // stack pointer at last context switch
} thread_ctx_t;

// ── Thread state ─────────────────────────────────────────────────────────────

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
    uint8_t        *kernel_stack;     // top of kernel stack (8KB)
    struct process *process;
    struct thread  *next;             // scheduler run-queue link
} thread_t;

// ── Process Control Block ─────────────────────────────────────────────────────

typedef struct process {
    uint64_t      pid;
    personality_t personality;
    pagemap_t    *pagemap;
    thread_t     *threads;            // thread list
    struct process *next;

    // Personality-specific data (filled by phase 3/4)
    union {
        struct {
            uint32_t uid, gid;
            uint64_t signal_mask;
        } linux;
        struct {
            void *handle_table;       // NT HANDLE table (stub)
            void *token;              // security token (stub)
        } windows;
    } pdata;
} process_t;

// ── API ───────────────────────────────────────────────────────────────────────

process_t *process_create(personality_t personality);
thread_t  *thread_create(process_t *proc, void (*entry)(void));
void       thread_exit(void);
