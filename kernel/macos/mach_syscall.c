#include "mach_syscall.h"
#include "platform/serial.h"
#include "sched/sched.h"
#include "sched/process.h"
#include "mm/user_memory.h"
#include <stdint.h>
#include <stddef.h>

/* ── BSD errno ────────────────────────────────────────────────────── */
#define ENOSYS_BSD  78
#define EBADF_BSD    9
#define EINVAL_BSD  22
#define EFAULT_BSD  14
#define BSD_WRITE_CHUNK_SIZE 256

/* ── macOS syscall numbers (x86_64, BSD class) ───────────────────── */
#define SYS_exit        1
#define SYS_write       4
#define SYS_read        3
#define SYS_open        5
#define SYS_close       6
#define SYS_getpid     20

/* ── Mach trap numbers (negative in RAX) ─────────────────────────── */
#define MACH_TRAP_mach_msg          (-31)
#define MACH_TRAP_task_self         (-28)
#define MACH_TRAP_thread_self       (-27)
#define MACH_TRAP_semaphore_signal  (-33)

/* ── BSD syscall implementations ─────────────────────────────────── */

static int64_t bsd_write(uint64_t fd, uint64_t buf_va, uint64_t len,
                          uint64_t a4, uint64_t a5, uint64_t a6) {
    (void)a4; (void)a5; (void)a6;
    /* fd 1 and 2 map to serial (same as Linux personality) */
    if (fd != 1 && fd != 2) return -EBADF_BSD;
    char chunk[BSD_WRITE_CHUNK_SIZE];
    for (uint64_t written = 0; written < len; ) {
        uint64_t size = len - written < sizeof(chunk) ? len - written : sizeof(chunk);
        if (copy_from_user(chunk, buf_va + written, size) < 0) return written ? (int64_t)written : -EFAULT_BSD;
        for (uint64_t index = 0; index < size; index++) serial_putc(chunk[index]);
        written += size;
    }
    return (int64_t)len;
}

static int64_t bsd_read(uint64_t fd, uint64_t buf_va, uint64_t len,
                         uint64_t a4, uint64_t a5, uint64_t a6) {
    (void)fd; (void)buf_va; (void)len; (void)a4; (void)a5; (void)a6;
    return 0;   /* no keyboard input yet */
}

static int64_t bsd_exit(uint64_t code, uint64_t a2, uint64_t a3,
                         uint64_t a4, uint64_t a5, uint64_t a6) {
    (void)code; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    serial_puts("[Mach] BSD exit: process exiting.\n");
    thread_t *t = sched_current();
    if (t) t->state = THREAD_DEAD;
    sched_yield();
    for (;;) __asm__ volatile ("hlt");
    __builtin_unreachable();
}

static int64_t bsd_getpid(uint64_t a1, uint64_t a2, uint64_t a3,
                            uint64_t a4, uint64_t a5, uint64_t a6) {
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    thread_t *t = sched_current();
    return t ? (int64_t)t->process->pid : 1;
}

static int64_t bsd_open(uint64_t path_va, uint64_t flags, uint64_t mode,
                         uint64_t a4, uint64_t a5, uint64_t a6) {
    (void)path_va; (void)flags; (void)mode; (void)a4; (void)a5; (void)a6;
    return -ENOSYS_BSD;   /* VFS open will be wired in a later step */
}

static int64_t bsd_close(uint64_t fd, uint64_t a2, uint64_t a3,
                           uint64_t a4, uint64_t a5, uint64_t a6) {
    (void)fd; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    return 0;
}

/* ── Mach trap stubs ─────────────────────────────────────────────── */

static int64_t mach_task_self(uint64_t a1, uint64_t a2, uint64_t a3,
                               uint64_t a4, uint64_t a5, uint64_t a6) {
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    return 1;   /* TASK_SELF_PORT stub */
}

static int64_t mach_thread_self(uint64_t a1, uint64_t a2, uint64_t a3,
                                  uint64_t a4, uint64_t a5, uint64_t a6) {
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    thread_t *t = sched_current();
    return t ? (int64_t)t->tid : 1;
}

static int64_t mach_msg_stub(uint64_t a1, uint64_t a2, uint64_t a3,
                               uint64_t a4, uint64_t a5, uint64_t a6) {
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6;
    return 0;   /* KERN_SUCCESS */
}

/* ── Dispatch ────────────────────────────────────────────────────── */

typedef int64_t (*mach_fn_t)(uint64_t, uint64_t, uint64_t,
                              uint64_t, uint64_t, uint64_t);

#define BSD_MAX  512
#define MACH_TRAP_BASE   32   /* index = (-nr - 1), max 32 traps tracked */

static mach_fn_t bsd_table[BSD_MAX];
static mach_fn_t mach_trap_table[MACH_TRAP_BASE];

void mach_syscall_init(void) {
    /* BSD syscalls */
    bsd_table[SYS_read]   = bsd_read;
    bsd_table[SYS_write]  = bsd_write;
    bsd_table[SYS_open]   = bsd_open;
    bsd_table[SYS_close]  = bsd_close;
    bsd_table[SYS_exit]   = bsd_exit;
    bsd_table[SYS_getpid] = bsd_getpid;

    /* Mach traps: index = (-nr - 1) to keep small positive index */
    mach_trap_table[-MACH_TRAP_task_self   - 1] = mach_task_self;
    mach_trap_table[-MACH_TRAP_thread_self - 1] = mach_thread_self;
    mach_trap_table[-MACH_TRAP_mach_msg    - 1] = mach_msg_stub;

    serial_puts("[Mach] Mach/BSD syscall table initialized.\n");
}

int64_t mach_dispatch(uint64_t nr,
                       uint64_t a1, uint64_t a2, uint64_t a3,
                       uint64_t a4, uint64_t a5, uint64_t a6) {
    if ((int64_t)nr < 0) {
        /* Mach trap */
        int idx = (int)(-(int64_t)nr) - 1;
        if (idx >= 0 && idx < MACH_TRAP_BASE && mach_trap_table[idx])
            return mach_trap_table[idx](a1, a2, a3, a4, a5, a6);
        return 0;   /* KERN_SUCCESS stub for unknown traps */
    }
    /* BSD syscall */
    if (nr < BSD_MAX && bsd_table[nr])
        return bsd_table[nr](a1, a2, a3, a4, a5, a6);
    return -ENOSYS_BSD;
}
