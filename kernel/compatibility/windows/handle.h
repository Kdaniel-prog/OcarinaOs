/* kernel/compatibility/windows/handle.h — per-process NT handle table: growable array with a free list, O(1) (see docs/kernel/kernel-hardening.md). */
#pragma once
#include <stdint.h>
#include "compatibility/linux/file/fd.h"
#include "sched/process.h"

// Pseudo-handles are 32-bit values, zero-extended by "mov r10d, imm32"; no table slot ever has these values.
#define NT_CURRENT_PROCESS ((uint64_t)(uint32_t)(-1))
#define NT_STDOUT_HANDLE   ((uint64_t)(uint32_t)(-11))
#define NT_STDERR_HANDLE   ((uint64_t)(uint32_t)(-12))

typedef struct handle_entry {
    open_file_t *file;          // NULL while the slot is on the free list
    uint32_t     next_free;     // free slot: index of the next free slot
} handle_entry_t;

typedef struct handle_table {
    handle_entry_t *entries;
    uint32_t        capacity;
    uint32_t        first_free;  // HANDLE_TABLE_NO_FREE_SLOT when every slot is used
} handle_table_t;

/* Installs file in the calling process's table and takes over its reference: the handle, or 0 (caller keeps it). */
uint64_t     handle_insert(open_file_t *file);
/* The open file behind a handle of the calling process, or NULL. */
open_file_t *handle_lookup(uint64_t handle);
/* 0, or -1 for a handle that is not open in the calling process. */
int          handle_close(uint64_t handle);
/* Closes every handle of a finished process: the NT personality's process release hook. */
void         handle_table_release(process_t *process);
