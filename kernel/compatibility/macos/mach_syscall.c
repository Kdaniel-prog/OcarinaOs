/* kernel/compatibility/macos/mach_syscall.c — BSD calls and Mach traps of the Mach-O test program (see docs/kernel/kernel-hardening.md, "NT and Mach personalities"). */
#include "mach_syscall.h"
#include "core/log/console.h"
#include "sched/sched.h"
#include "sched/process.h"
#include "mm/virtual/user_memory.h"
#include <stdint.h>
#include <stddef.h>

#define BSD_EBADF   9
#define BSD_EFAULT 14
#define BSD_ENOSYS 78
#define BSD_WRITE_CHUNK_SIZE 256
#define RFLAGS_CARRY 0x1   // XNU returns a BSD error as a positive errno in RAX with the carry flag set

#define BSD_SYS_EXIT    1
#define BSD_SYS_READ    3
#define BSD_SYS_WRITE   4
#define BSD_SYS_OPEN    5
#define BSD_SYS_CLOSE   6
#define BSD_SYS_GETPID 20
#define BSD_STANDARD_INPUT  0
#define BSD_STANDARD_OUTPUT 1
#define BSD_STANDARD_ERROR  2

// Mach traps arrive as negative numbers in RAX.
#define MACH_TRAP_THREAD_SELF 27
#define MACH_TRAP_TASK_SELF   28
#define MACH_TRAP_MACH_MSG    31
#define MACH_TASK_SELF_PORT     1
#define KERN_INVALID_ARGUMENT   4
#define MACH_SEND_INVALID_DEST  0x10000003

static int64_t bsd_write(uint64_t descriptor, uint64_t buffer, uint64_t length) {
    if (descriptor != BSD_STANDARD_OUTPUT && descriptor != BSD_STANDARD_ERROR) return -BSD_EBADF;
    if (length && !user_range_valid(buffer, length)) return -BSD_EFAULT;
    char chunk[BSD_WRITE_CHUNK_SIZE];
    for (uint64_t written = 0; written < length; ) {
        uint64_t size = length - written < sizeof(chunk) ? length - written : sizeof(chunk);
        if (copy_from_user(chunk, buffer + written, size) < 0) return written ? (int64_t)written : -BSD_EFAULT;
        console_write(chunk, size);
        written += size;
    }
    return (int64_t)length;
}

/* No keyboard input yet: standard input is at end of file. */
static int64_t bsd_read(uint64_t descriptor) {
    return descriptor == BSD_STANDARD_INPUT ? 0 : -BSD_EBADF;
}

static int64_t bsd_exit(uint64_t code) {
    process_exit_current((int)code);
}

static int64_t bsd_getpid(void) {
    return (int64_t)sched_current()->process->pid;
}

static int64_t bsd_open(void) {
    return -BSD_ENOSYS;
}

static int64_t bsd_close(uint64_t descriptor) {
    return descriptor <= BSD_STANDARD_ERROR ? 0 : -BSD_EBADF;
}

static int64_t mach_task_self(void) {
    return MACH_TASK_SELF_PORT;
}

static int64_t mach_thread_self(void) {
    return (int64_t)sched_current()->tid;
}

/* There are no ports to send to yet. */
static int64_t mach_msg(void) {
    return MACH_SEND_INVALID_DEST;
}

typedef int64_t (*mach_call_t)(uint64_t first, uint64_t second, uint64_t third);
#define MACH_CALL(function) ((mach_call_t)(void *)(function))
#define TABLE_SIZE(table) (sizeof(table) / sizeof((table)[0]))

static const mach_call_t bsd_calls[] = {
    [BSD_SYS_EXIT]   = MACH_CALL(bsd_exit),
    [BSD_SYS_READ]   = MACH_CALL(bsd_read),
    [BSD_SYS_WRITE]  = MACH_CALL(bsd_write),
    [BSD_SYS_OPEN]   = MACH_CALL(bsd_open),
    [BSD_SYS_CLOSE]  = MACH_CALL(bsd_close),
    [BSD_SYS_GETPID] = MACH_CALL(bsd_getpid),
};

static const mach_call_t mach_traps[] = {
    [MACH_TRAP_THREAD_SELF] = MACH_CALL(mach_thread_self),
    [MACH_TRAP_TASK_SELF]   = MACH_CALL(mach_task_self),
    [MACH_TRAP_MACH_MSG]    = MACH_CALL(mach_msg),
};

static void bsd_return(trap_frame_t *frame, int64_t result) {
    if (result < 0) {
        frame->rax = (uint64_t)-result;
        frame->rflags |= RFLAGS_CARRY;
        return;
    }
    frame->rax = (uint64_t)result;
    frame->rflags &= ~(uint64_t)RFLAGS_CARRY;
}

/* Unknown traps return kern_invalid's KERN_INVALID_ARGUMENT; unknown BSD calls ENOSYS (docs/kernel/kernel-hardening.md). */
void mach_dispatch(trap_frame_t *frame) {
    if ((int64_t)frame->vector < 0) {
        uint64_t trap = 0 - frame->vector;
        mach_call_t call = trap < TABLE_SIZE(mach_traps) ? mach_traps[trap] : NULL;
        frame->rax = call ? (uint64_t)call(frame->rdi, frame->rsi, frame->rdx) : KERN_INVALID_ARGUMENT;
        return;
    }
    mach_call_t call = frame->vector < TABLE_SIZE(bsd_calls) ? bsd_calls[frame->vector] : NULL;
    bsd_return(frame, call ? call(frame->rdi, frame->rsi, frame->rdx) : -BSD_ENOSYS);
}
