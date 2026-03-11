#include "nt_syscall.h"
#include "handle.h"
#include "../../hal/serial.h"
#include "../../kernel/sched/sched.h"
#include "../../kernel/sched/process.h"
#include <stdint.h>
#include <stddef.h>

// ── NTSTATUS codes ────────────────────────────────────────────────────────────
#define STATUS_SUCCESS          ((int64_t)0x00000000)
#define STATUS_NOT_IMPLEMENTED  ((int64_t)(int32_t)0xC0000002)
#define STATUS_INVALID_HANDLE   ((int64_t)(int32_t)0xC0000008)
#define STATUS_INVALID_PARAMETER ((int64_t)(int32_t)0xC000000D)

// ── Helper: is the handle a writable console handle? ─────────────────────────

static int is_console_write_handle(uint64_t handle) {
    return handle == NT_STDOUT_HANDLE || handle == NT_STDERR_HANDLE;
}

// ── NtWriteFile (syscall 0x0008) ─────────────────────────────────────────────
//
// Full Windows signature:
//   NtWriteFile(FileHandle, Event, ApcRoutine, ApcContext,
//               IoStatusBlock, Buffer, Length, ByteOffset, Key)
//
// Phase-4 simplified convention used by wintest.asm:
//   NT arg1 (r10) = FileHandle
//   NT arg2 (rdx) = Buffer virtual address
//   NT arg3 (r8)  = Length in bytes
//   NT arg4 (r9)  = 0 (unused)
//
// During syscall handling the user pagemap is still active (CR3 unchanged),
// so user virtual addresses are directly dereferenceable from kernel code.

static int64_t sys_NtWriteFile(uint64_t handle, uint64_t buffer_va,
                                uint64_t length, uint64_t reserved,
                                uint64_t _a5, uint64_t _a6) {
    (void)reserved; (void)_a5; (void)_a6;

    if (!is_console_write_handle(handle)) {
        return STATUS_INVALID_HANDLE;
    }
    if (length == 0) return STATUS_SUCCESS;

    // User pagemap is active – buffer_va is directly accessible.
    const uint8_t *buf = (const uint8_t *)buffer_va;
    for (uint64_t i = 0; i < length; i++) {
        serial_putc(buf[i]);
    }
    return STATUS_SUCCESS;
}

// ── NtTerminateProcess (syscall 0x002C) ──────────────────────────────────────
//
// NtTerminateProcess(ProcessHandle, ExitStatus)
//   NT arg1 (r10) = ProcessHandle  (-1 = current process)
//   NT arg2 (rdx) = ExitStatus

static int64_t sys_NtTerminateProcess(uint64_t handle, uint64_t exit_status,
                                       uint64_t _a3, uint64_t _a4,
                                       uint64_t _a5, uint64_t _a6) {
    (void)exit_status; (void)_a3; (void)_a4; (void)_a5; (void)_a6;

    // Only support terminating the current process for now.
    if (handle != NT_CURRENT_PROCESS && handle != 0) {
        return STATUS_INVALID_HANDLE;
    }

    serial_puts("[NT] NtTerminateProcess: process exiting.\n");

    thread_t *t = sched_current();
    if (t) t->state = THREAD_DEAD;

    sched_yield();
    // sched_yield() does not return once the thread is dead.
    for (;;) __asm__ volatile ("hlt");
}

// ── NtClose (syscall 0x000F) ──────────────────────────────────────────────────
// Simplified stub – our handle table is not yet fully wired up.

static int64_t sys_NtClose(uint64_t handle, uint64_t _a2, uint64_t _a3,
                             uint64_t _a4, uint64_t _a5, uint64_t _a6) {
    (void)handle; (void)_a2; (void)_a3; (void)_a4; (void)_a5; (void)_a6;
    return STATUS_SUCCESS;
}

// ── NtQuerySystemInformation (syscall 0x0036) ─────────────────────────────────
// Stub – return STATUS_NOT_IMPLEMENTED so callers can fall back gracefully.

static int64_t sys_NtQuerySystemInformation(uint64_t _a1, uint64_t _a2,
                                              uint64_t _a3, uint64_t _a4,
                                              uint64_t _a5, uint64_t _a6) {
    (void)_a1; (void)_a2; (void)_a3; (void)_a4; (void)_a5; (void)_a6;
    return STATUS_NOT_IMPLEMENTED;
}

// ── Registration ─────────────────────────────────────────────────────────────

typedef int64_t (*nt_fn_t)(uint64_t, uint64_t, uint64_t,
                            uint64_t, uint64_t, uint64_t);

void nt_register_syscalls(nt_fn_t *table, int max) {
    if (max > 0x000F) table[0x000F] = sys_NtClose;
    if (max > 0x0008) table[0x0008] = sys_NtWriteFile;
    if (max > 0x002C) table[0x002C] = sys_NtTerminateProcess;
    if (max > 0x0036) table[0x0036] = sys_NtQuerySystemInformation;
}
