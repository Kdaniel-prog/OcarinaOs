#pragma once
#include <stdint.h>

// ── Predefined handle values (match Windows conventions) ─────────────────────
// GetCurrentProcess() / GetCurrentThread() return these pseudo-handles.
// Cast via (uint32_t) to match the zero-extended value from user code that uses
// "mov r10, -1" (32-bit imm, zero-extended to 64-bit).

#define NT_CURRENT_PROCESS ((uint64_t)(uint32_t)(-1))   // 0x00000000FFFFFFFF
#define NT_CURRENT_THREAD  ((uint64_t)(uint32_t)(-2))   // 0x00000000FFFFFFFE

// GetStdHandle() predefined values
#define NT_STDIN_HANDLE    ((uint64_t)(uint32_t)(-10))  // 0x00000000FFFFFFF6
#define NT_STDOUT_HANDLE   ((uint64_t)(uint32_t)(-11))  // 0x00000000FFFFFFF5
#define NT_STDERR_HANDLE   ((uint64_t)(uint32_t)(-12))  // 0x00000000FFFFFFF4

// ── Handle entry ──────────────────────────────────────────────────────────────

typedef enum {
    HANDLE_TYPE_NONE    = 0,
    HANDLE_TYPE_SERIAL,     // maps to serial console (stdin/stdout/stderr)
    HANDLE_TYPE_PROCESS,    // kernel process_t pointer
    HANDLE_TYPE_THREAD,     // kernel thread_t pointer
} handle_type_t;

typedef struct {
    handle_type_t type;
    uint32_t      flags;
    void         *object;   // pointer to underlying kernel object (if any)
} handle_entry_t;

// ── Handle table ─────────────────────────────────────────────────────────────
// Index 0 is always invalid (HANDLE 0 = invalid in NT).

#define HANDLE_TABLE_MAX 64

typedef struct {
    handle_entry_t entries[HANDLE_TABLE_MAX];
} handle_table_t;

// Allocate and initialize a new handle table.
// Pre-populates handles for stdin/stdout/stderr (via serial).
handle_table_t *handle_table_create(void);

// Resolve a user HANDLE value.
// Returns NULL for predefined pseudo-handles or invalid handles.
// Predefined pseudo-handles (NT_STDIN/STDOUT/STDERR/CURRENT_PROCESS) are
// recognized directly by NT syscall implementations without table lookup.
handle_entry_t *handle_table_get(handle_table_t *ht, uint64_t handle);
