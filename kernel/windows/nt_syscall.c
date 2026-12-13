/* kernel/windows/nt_syscall.c — the NT services of small PE tools (see docs/security.md, "NT and Mach personalities"). */
#include "nt_syscall.h"
#include "handle.h"
#include "platform/serial.h"
#include "../../kernel/sched/process.h"
#include "../../kernel/vfs/dentry.h"
#include "../../kernel/linux/linux_uapi.h"
#include "../../kernel/mm/heap.h"
#include "../../kernel/mm/user_memory.h"
#include <stdint.h>
#include <stddef.h>

#define STATUS_SUCCESS                ((int64_t)0x00000000)
#define STATUS_UNSUCCESSFUL           ((int64_t)(int32_t)0xC0000001)
#define STATUS_NOT_IMPLEMENTED        ((int64_t)(int32_t)0xC0000002)
#define STATUS_ACCESS_VIOLATION       ((int64_t)(int32_t)0xC0000005)
#define STATUS_INVALID_HANDLE         ((int64_t)(int32_t)0xC0000008)
#define STATUS_INVALID_DEVICE_REQUEST ((int64_t)(int32_t)0xC0000010)
#define STATUS_END_OF_FILE            ((int64_t)(int32_t)0xC0000011)
#define STATUS_NO_MEMORY              ((int64_t)(int32_t)0xC0000017)
#define STATUS_INVALID_SYSTEM_SERVICE ((int64_t)(int32_t)0xC000001C)
#define STATUS_OBJECT_NAME_NOT_FOUND  ((int64_t)(int32_t)0xC0000034)
#define STATUS_INSUFFICIENT_RESOURCES ((int64_t)(int32_t)0xC000009A)

// Windows 10 build 19041 service numbers.
#define NT_SERVICE_READ_FILE                 0x0006
#define NT_SERVICE_WRITE_FILE                0x0008
#define NT_SERVICE_CLOSE                     0x000F
#define NT_SERVICE_TERMINATE_PROCESS         0x002C
#define NT_SERVICE_QUERY_SYSTEM_INFORMATION  0x0036
#define NT_SERVICE_CREATE_FILE               0x0055

#define NT_GENERIC_WRITE    0x40000000
#define NT_COPY_CHUNK_SIZE  256
#define NT_READ_CHUNK_SIZE  4096

static int console_write_handle(uint64_t handle) {
    return handle == NT_STDOUT_HANDLE || handle == NT_STDERR_HANDLE;
}

/* Simplified for wintest: NtWriteFile(FileHandle, Buffer, Length) on the console handles only. */
static int64_t sys_NtWriteFile(uint64_t handle, uint64_t buffer, uint64_t length) {
    if (!console_write_handle(handle)) return STATUS_INVALID_HANDLE;
    if (length && !user_range_valid(buffer, length)) return STATUS_ACCESS_VIOLATION;
    char chunk[NT_COPY_CHUNK_SIZE];
    for (uint64_t written = 0; written < length; ) {
        uint64_t size = length - written < sizeof(chunk) ? length - written : sizeof(chunk);
        if (copy_from_user(chunk, buffer + written, size) < 0) return STATUS_ACCESS_VIOLATION;
        for (uint64_t index = 0; index < size; index++) serial_putc(chunk[index]);
        written += size;
    }
    return STATUS_SUCCESS;
}

static int64_t sys_NtTerminateProcess(uint64_t process_handle, uint64_t exit_status) {
    if (process_handle != NT_CURRENT_PROCESS && process_handle != 0) return STATUS_INVALID_HANDLE;
    process_exit_current((int)(uint32_t)exit_status);
}

/* Regular files only: devices and pipes would block on Linux wait queues an NT thread cannot use. */
static int64_t open_regular_file(uint64_t path_address, uint32_t status_flags, open_file_t **file) {
    char path[VFS_PATH_MAX];
    int64_t path_length = copy_string_from_user(path, path_address, sizeof(path));
    if (path_length < 0) return STATUS_ACCESS_VIOLATION;
    if (path_length == (int64_t)sizeof(path)) return STATUS_OBJECT_NAME_NOT_FOUND;
    dentry_t *dentry = NULL;
    if (vfs_lookup_dentry(path, 1, &dentry) < 0) return STATUS_OBJECT_NAME_NOT_FOUND;
    int64_t status = STATUS_INVALID_DEVICE_REQUEST;
    if (dentry->vnode->type == VFS_TYPE_REG)
        status = open_file_from_dentry(dentry, status_flags, file) < 0 ? STATUS_UNSUCCESSFUL : STATUS_SUCCESS;
    dentry_release(dentry);
    return status;
}

/* Simplified for wintest: NtCreateFile(FileHandle*, DesiredAccess, path string). */
static int64_t sys_NtCreateFile(uint64_t handle_address, uint64_t desired_access, uint64_t path_address) {
    open_file_t *file = NULL;
    int64_t status = open_regular_file(path_address, (desired_access & NT_GENERIC_WRITE) ? O_RDWR : O_RDONLY, &file);
    if (status != STATUS_SUCCESS) return status;
    uint64_t handle = handle_insert(file);
    if (!handle) { open_file_release(file); return STATUS_INSUFFICIENT_RESOURCES; }
    if (put_user(handle, handle_address) == 0) return STATUS_SUCCESS;
    handle_close(handle);
    return STATUS_ACCESS_VIOLATION;
}

/* NT processes are single-threaded, so nothing closes the handle while the read sleeps. */
static int64_t read_to_user(open_file_t *file, uint64_t buffer, uint64_t length, uint8_t *bounce) {
    uint64_t total = 0;
    while (total < length) {
        uint64_t chunk = length - total < NT_READ_CHUNK_SIZE ? length - total : NT_READ_CHUNK_SIZE;
        int64_t count = file->operations->read(file, bounce, chunk);
        if (count < 0) return total ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
        if (copy_to_user(buffer + total, bounce, (uint64_t)count) < 0) {
            file->position -= (uint64_t)count;   // undelivered bytes stay unread
            return STATUS_ACCESS_VIOLATION;
        }
        total += (uint64_t)count;
        if ((uint64_t)count < chunk) break;
    }
    return total || !length ? STATUS_SUCCESS : STATUS_END_OF_FILE;
}

/* Simplified for wintest: NtReadFile(FileHandle, Buffer, Length, ByteOffset* or NULL for the current position). */
static int64_t sys_NtReadFile(uint64_t handle, uint64_t buffer, uint64_t length, uint64_t byte_offset_address) {
    open_file_t *file = handle_lookup(handle);
    if (!file) return STATUS_INVALID_HANDLE;
    if (length && !user_range_valid(buffer, length)) return STATUS_ACCESS_VIOLATION;
    if (byte_offset_address) {
        uint64_t byte_offset;
        if (get_user(byte_offset, byte_offset_address) < 0) return STATUS_ACCESS_VIOLATION;
        file->position = byte_offset;
    }
    uint8_t *bounce = kmalloc(NT_READ_CHUNK_SIZE);
    if (!bounce) return STATUS_NO_MEMORY;
    int64_t status = read_to_user(file, buffer, length, bounce);
    kfree(bounce);
    return status;
}

static int64_t sys_NtClose(uint64_t handle) {
    return handle_close(handle) == 0 ? STATUS_SUCCESS : STATUS_INVALID_HANDLE;
}

static int64_t sys_NtQuerySystemInformation(void) {
    return STATUS_NOT_IMPLEMENTED;
}

typedef int64_t (*nt_service_t)(uint64_t first, uint64_t second, uint64_t third, uint64_t fourth);
#define NT_SERVICE(function) ((nt_service_t)(void *)(function))

static const nt_service_t nt_services[] = {
    [NT_SERVICE_READ_FILE]                = NT_SERVICE(sys_NtReadFile),
    [NT_SERVICE_WRITE_FILE]               = NT_SERVICE(sys_NtWriteFile),
    [NT_SERVICE_CLOSE]                    = NT_SERVICE(sys_NtClose),
    [NT_SERVICE_TERMINATE_PROCESS]        = NT_SERVICE(sys_NtTerminateProcess),
    [NT_SERVICE_QUERY_SYSTEM_INFORMATION] = NT_SERVICE(sys_NtQuerySystemInformation),
    [NT_SERVICE_CREATE_FILE]              = NT_SERVICE(sys_NtCreateFile),
};
#define NT_SERVICE_COUNT (sizeof(nt_services) / sizeof(nt_services[0]))

/* The x64 ntdll stub moves argument 1 to R10 ("mov r10, rcx"); arguments 2-4 are in RDX, R8, R9. */
void nt_dispatch(trap_frame_t *frame) {
    uint64_t number = frame->vector;
    if (number >= NT_SERVICE_COUNT || !nt_services[number]) {
        frame->rax = (uint64_t)STATUS_INVALID_SYSTEM_SERVICE;
        return;
    }
    frame->rax = (uint64_t)nt_services[number](frame->r10, frame->rdx, frame->r8, frame->r9);
}

void nt_syscall_init(void) {
    process_set_release_hook(PERSONALITY_WINDOWS, handle_table_release);
    serial_puts("[NT] NT syscall table initialized.\n");
}
