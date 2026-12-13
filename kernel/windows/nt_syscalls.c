#include "nt_syscall.h"
#include "handle.h"
#include "platform/serial.h"
#include "../../kernel/sched/sched.h"
#include "../../kernel/sched/process.h"
#include "../../kernel/vfs/vfs.h"
#include "../../kernel/ipc/ipc_bridge.h"
#include "../../kernel/mm/heap.h"
#include "../../kernel/mm/user_memory.h"
#include <stdint.h>
#include <stddef.h>

// ── NTSTATUS codes ────────────────────────────────────────────────────────────
#define STATUS_SUCCESS          ((int64_t)0x00000000)
#define STATUS_NOT_IMPLEMENTED  ((int64_t)(int32_t)0xC0000002)
#define STATUS_INVALID_HANDLE   ((int64_t)(int32_t)0xC0000008)
#define STATUS_INVALID_PARAMETER ((int64_t)(int32_t)0xC000000D)
#define STATUS_ACCESS_VIOLATION ((int64_t)(int32_t)0xC0000005)
#define STATUS_NO_MEMORY        ((int64_t)(int32_t)0xC0000017)
#define NT_COPY_CHUNK_SIZE      256
#define NT_PATH_MAX             1024
#define NT_READ_CHUNK_SIZE      4096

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

static int64_t sys_NtWriteFile(uint64_t handle, uint64_t buffer_va,
                                uint64_t length, uint64_t reserved,
                                uint64_t _a5, uint64_t _a6) {
    (void)reserved; (void)_a5; (void)_a6;

    if (!is_console_write_handle(handle)) {
        return STATUS_INVALID_HANDLE;
    }
    if (length == 0) return STATUS_SUCCESS;

    char chunk[NT_COPY_CHUNK_SIZE];
    for (uint64_t written = 0; written < length; ) {
        uint64_t size = length - written < sizeof(chunk) ? length - written : sizeof(chunk);
        if (copy_from_user(chunk, buffer_va + written, size) < 0) return STATUS_ACCESS_VIOLATION;
        for (uint64_t index = 0; index < size; index++) serial_putc(chunk[index]);
        written += size;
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

// ── NtCreateFile (syscall 0x0055) ─────────────────────────────────────────────
//
// Simplified convention: wintest can open VFS paths via NT.
// NT arg1 (r10) = FileHandle* (pointer to receive handle)
// NT arg2 (rdx) = DesiredAccess
// NT arg3 (r8)  = ObjectAttributes* — we treat this as a (char*) path pointer
// NT arg4 (r9)  = IoStatusBlock* (ignored for now)
// NT arg5 (pushed on stack before syscall, passed as a5) = CreateDisposition
//
// Returns STATUS_SUCCESS or STATUS_OBJECT_NAME_NOT_FOUND.

#define STATUS_OBJECT_NAME_NOT_FOUND ((int64_t)(int32_t)0xC0000034)

static int64_t sys_NtCreateFile(uint64_t handle_ptr, uint64_t access,
                                  uint64_t path_va, uint64_t io_status,
                                  uint64_t disposition, uint64_t _a6) {
    (void)access; (void)io_status; (void)disposition; (void)_a6;

    char path[NT_PATH_MAX];
    int64_t path_length = copy_string_from_user(path, path_va, sizeof(path));
    if (path_length < 0) return STATUS_ACCESS_VIOLATION;
    if (path_length == (int64_t)sizeof(path)) return STATUS_OBJECT_NAME_NOT_FOUND;
    vnode_t *vn = NULL;
    int flags = VFS_O_RDONLY;
    if (access & 0x40000000) flags = VFS_O_RDWR;   /* GENERIC_WRITE bit */

    int r = vfs_lookup(path, &vn);
    if (r < 0) return STATUS_OBJECT_NAME_NOT_FOUND;

    int idx = ipc_alloc(vn, flags);
    if (idx < 0) { vnode_release(vn); return STATUS_NOT_IMPLEMENTED; }

    int64_t h = ipc_fd_to_handle(idx);
    if (handle_ptr && put_user(h, handle_ptr) < 0) return STATUS_ACCESS_VIOLATION;
    return STATUS_SUCCESS;
}

// ── NtReadFile (syscall 0x0006) ───────────────────────────────────────────────
//
// NT arg1 (r10) = FileHandle
// NT arg2 (rdx) = Buffer
// NT arg3 (r8)  = Length
// NT arg4 (r9)  = ByteOffset* (NULL = use current position)

static int64_t sys_NtReadFile(uint64_t handle, uint64_t buffer_va,
                               uint64_t length, uint64_t byte_offset_va,
                               uint64_t _a5, uint64_t _a6) {
    (void)_a5; (void)_a6;

    int fd = ipc_handle_to_fd((int64_t)handle);
    ipc_file_t *f = ipc_get(fd);
    if (!f) return STATUS_INVALID_HANDLE;

    uint64_t off = f->offset;
    if (byte_offset_va && get_user(off, byte_offset_va) < 0) return STATUS_ACCESS_VIOLATION;
    uint8_t *bounce = kmalloc(NT_READ_CHUNK_SIZE);
    if (!bounce) return STATUS_NO_MEMORY;
    int64_t status = STATUS_SUCCESS;
    uint64_t total = 0;
    while (total < length) {
        uint64_t size = length - total < NT_READ_CHUNK_SIZE ? length - total : NT_READ_CHUNK_SIZE;
        int64_t n = vfs_read(f->vnode, bounce, off + total, size);
        if (n < 0) { status = total ? STATUS_SUCCESS : STATUS_INVALID_HANDLE; break; }
        if (copy_to_user(buffer_va + total, bounce, (uint64_t)n) < 0) { status = STATUS_ACCESS_VIOLATION; break; }
        total += (uint64_t)n;
        if ((uint64_t)n < size) break;
    }
    kfree(bounce);
    f->offset = off + total;
    return status;
}

// ── NtClose (syscall 0x000F) ──────────────────────────────────────────────────

static int64_t sys_NtClose(uint64_t handle, uint64_t _a2, uint64_t _a3,
                             uint64_t _a4, uint64_t _a5, uint64_t _a6) {
    (void)_a2; (void)_a3; (void)_a4; (void)_a5; (void)_a6;
    int fd = ipc_handle_to_fd((int64_t)handle);
    if (fd >= 0) {
        ipc_file_t *f = ipc_get(fd);
        if (f) { vnode_release(f->vnode); ipc_free(fd); }
    }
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
    if (max > 0x0006) table[0x0006] = sys_NtReadFile;
    if (max > 0x0008) table[0x0008] = sys_NtWriteFile;
    if (max > 0x000F) table[0x000F] = sys_NtClose;
    if (max > 0x002C) table[0x002C] = sys_NtTerminateProcess;
    if (max > 0x0036) table[0x0036] = sys_NtQuerySystemInformation;
    if (max > 0x0055) table[0x0055] = sys_NtCreateFile;
}
