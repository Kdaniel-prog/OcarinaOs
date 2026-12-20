#include "syscall.h"
#include "compatibility/linux/process/task.h"
#include "compatibility/linux/signal/signalfd/signalfd.h"
#include "compatibility/linux/file/access/file_permissions.h"
#include "compatibility/linux/vdso/vdso.h"
#include "hal/platform/serial.h"
#include "sched/sched.h"
#include "sched/kernel_lock.h"
#include "compatibility/windows/nt_syscall.h"
#include "compatibility/macos/mach_syscall.h"
#include <stddef.h>

static syscall_fn_t syscall_table[SYSCALL_MAX];
static uint8_t syscall_lock_free[SYSCALL_MAX];

/* Calls that run without the kernel lock; each one's own locking is listed in docs/kernel/scheduler.md ("Lock-free system calls"). */
static const uint16_t lock_free_syscalls[] = {
    0,   /* read */
    1,   /* write */
    2,   /* open */
    3,   /* close */
    4,   /* stat */
    5,   /* fstat */
    6,   /* lstat */
    7,   /* poll */
    8,   /* lseek */
    9,   /* mmap */
    10,  /* mprotect */
    11,  /* munmap */
    12,  /* brk */
    13,  /* rt_sigaction */
    14,  /* rt_sigprocmask */
    15,  /* rt_sigreturn */
    16,  /* ioctl */
    17,  /* pread64 */
    18,  /* pwrite64 */
    19,  /* readv */
    20,  /* writev */
    21,  /* access */
    22,  /* pipe */
    23,  /* select */
    24,  /* sched_yield */
    25,  /* mremap */
    26,  /* msync */
    28,  /* madvise */
    32,  /* dup */
    33,  /* dup2 */
    34,  /* pause */
    35,  /* nanosleep */
    39,  /* getpid */
    40,  /* sendfile */
    41,  /* socket */
    42,  /* connect */
    43,  /* accept */
    44,  /* sendto */
    45,  /* recvfrom */
    46,  /* sendmsg */
    47,  /* recvmsg */
    48,  /* shutdown */
    49,  /* bind */
    50,  /* listen */
    51,  /* getsockname */
    52,  /* getpeername */
    53,  /* socketpair */
    54,  /* setsockopt */
    55,  /* getsockopt */
    56,  /* clone */
    57,  /* fork */
    58,  /* vfork */
    59,  /* execve */
    60,  /* exit */
    61,  /* wait4 */
    62,  /* kill */
    63,  /* uname */
    72,  /* fcntl */
    73,  /* flock */
    74,  /* fsync */
    75,  /* fdatasync */
    76,  /* truncate */
    77,  /* ftruncate */
    79,  /* getcwd */
    80,  /* chdir */
    81,  /* fchdir */
    82,  /* rename */
    83,  /* mkdir */
    84,  /* rmdir */
    85,  /* creat */
    87,  /* unlink */
    88,  /* symlink */
    89,  /* readlink */
    90,  /* chmod */
    91,  /* fchmod */
    92,  /* chown */
    93,  /* fchown */
    94,  /* lchown */
    95,  /* umask */
    96,  /* gettimeofday */
    97,  /* getrlimit */
    98,  /* getrusage */
    99,  /* sysinfo */
    100, /* times */
    102, /* getuid */
    103, /* syslog */
    104, /* getgid */
    105, /* setuid */
    106, /* setgid */
    107, /* geteuid */
    108, /* getegid */
    109, /* setpgid */
    110, /* getppid */
    111, /* getpgrp */
    112, /* setsid */
    113, /* setreuid */
    114, /* setregid */
    115, /* getgroups */
    116, /* setgroups */
    117, /* setresuid */
    118, /* getresuid */
    119, /* setresgid */
    120, /* getresgid */
    121, /* getpgid */
    122, /* setfsuid */
    123, /* setfsgid */
    124, /* getsid */
    125, /* capget */
    126, /* capset */
    127, /* rt_sigpending */
    128, /* rt_sigtimedwait */
    129, /* rt_sigqueueinfo */
    130, /* rt_sigsuspend */
    131, /* sigaltstack */
    135, /* personality */
    137, /* statfs */
    138, /* fstatfs */
    140, /* getpriority */
    141, /* setpriority */
    149, /* mlock */
    150, /* munlock */
    151, /* mlockall */
    152, /* munlockall */
    157, /* prctl */
    158, /* arch_prctl */
    159, /* adjtimex */
    160, /* setrlimit */
    162, /* sync */
    164, /* settimeofday */
    165, /* mount */
    166, /* umount2 */
    167, /* swapon */
    168, /* swapoff */
    169, /* reboot */
    170, /* sethostname */
    171, /* setdomainname */
    186, /* gettid */
    187, /* readahead */
    200, /* tkill */
    201, /* time */
    202, /* futex */
    203, /* sched_setaffinity */
    204, /* sched_getaffinity */
    213, /* epoll_create */
    217, /* getdents64 */
    218, /* set_tid_address */
    221, /* fadvise64 */
    227, /* clock_settime */
    228, /* clock_gettime */
    229, /* clock_getres */
    230, /* clock_nanosleep */
    231, /* exit_group */
    232, /* epoll_wait */
    233, /* epoll_ctl */
    234, /* tgkill */
    246, /* kexec_load */
    247, /* waitid */
    253, /* inotify_init */
    254, /* inotify_add_watch */
    255, /* inotify_rm_watch */
    257, /* openat */
    258, /* mkdirat */
    260, /* fchownat */
    262, /* newfstatat */
    263, /* unlinkat */
    264, /* renameat */
    266, /* symlinkat */
    267, /* readlinkat */
    268, /* fchmodat */
    269, /* faccessat */
    270, /* pselect6 */
    271, /* ppoll */
    272, /* unshare */
    273, /* set_robust_list */
    274, /* get_robust_list */
    277, /* sync_file_range */
    280, /* utimensat */
    281, /* epoll_pwait */
    282, /* signalfd */
    283, /* timerfd_create */
    284, /* eventfd */
    285, /* fallocate */
    286, /* timerfd_settime */
    287, /* timerfd_gettime */
    288, /* accept4 */
    289, /* signalfd4 */
    290, /* eventfd2 */
    291, /* epoll_create1 */
    292, /* dup3 */
    293, /* pipe2 */
    294, /* inotify_init1 */
    295, /* preadv */
    296, /* pwritev */
    297, /* rt_tgsigqueueinfo */
    299, /* recvmmsg */
    302, /* prlimit64 */
    305, /* clock_adjtime */
    306, /* syncfs */
    307, /* sendmmsg */
    308, /* setns */
    309, /* getcpu */
    316, /* renameat2 */
    318, /* getrandom */
    319, /* memfd_create */
    322, /* execveat */
    325, /* mlock2 */
    326, /* copy_file_range */
    332, /* statx */
    400, /* shm_create */
    435, /* clone3 */
    436, /* close_range */
    439, /* faccessat2 */
    441, /* epoll_pwait2 */
    449, /* futex_waitv */
};

static int interrupted_result(int64_t result) {
    return result == -EINTR || result == -ERESTARTSYS || result == -ERESTARTNOINTR;
}

/* A lock-free call returns straight to user mode unless signals, a stop, a freeze, io_uring work or a restart wait. */
static void return_from_lock_free_call(linux_thread_t *thread, trap_frame_t *frame) {
    if (interrupted_result((int64_t)frame->rax) || linux_return_work_pending(thread, frame)) linux_return_from_syscall(frame);
    else accounting_user_return(thread);
}

void syscall_handle(trap_frame_t *frame) {
    personality_t personality = sched_current()->process->personality;
    if (personality == PERSONALITY_WINDOWS || personality == PERSONALITY_MACOS) {
        // NT and Mach calls take their own locks (docs/kernel/kernel-hardening.md, "Locking").
        if (personality == PERSONALITY_WINDOWS) nt_dispatch(frame);
        else mach_dispatch(frame);
        // NT and Mach have no signals: a register state IRETQ cannot return to ends the process (SEC-1).
        if (!user_register_state_valid(frame)) process_exit_current(PROCESS_EXIT_STATUS_FAULT);
        return;
    }
    uint64_t number = frame->vector;
    int lock_free = number < SYSCALL_MAX && syscall_lock_free[number];
    if (!lock_free) kernel_lock_acquire();
    linux_thread_t *thread = linux_current_thread();
    accounting_kernel_enter(thread);
    int64_t result = -ENOSYS;
    if (number < SYSCALL_MAX && syscall_table[number])
        result = syscall_table[number](frame->rdi, frame->rsi, frame->rdx, frame->r10, frame->r8, frame->r9);
    frame->rax = (uint64_t)result;
    if (lock_free) return_from_lock_free_call(thread, frame);
    else linux_return_from_syscall(frame);
}

/* The syscall MSRs are set per CPU by cpu_initialize_current (kernel/hal/cpu/cpu.c). */
void linux_syscall_init(void) {
    linux_file_permissions_initialize();
    vdso_initialize();
    linux_register_file_syscalls(syscall_table);
    linux_register_process_syscalls(syscall_table);
    linux_register_signal_syscalls(syscall_table);
    linux_register_memory_syscalls(syscall_table);
    linux_register_futex_syscalls(syscall_table);
    linux_register_time_syscalls(syscall_table);
    linux_register_poll_syscalls(syscall_table);
    linux_register_socket_syscalls(syscall_table);
    linux_register_event_syscalls(syscall_table);
    linux_register_signalfd_syscalls(syscall_table);
    linux_register_filesystem_syscalls(syscall_table);
    linux_register_system_syscalls(syscall_table);
    linux_register_reboot_syscalls(syscall_table);
    linux_register_scheduler_syscalls(syscall_table);
    linux_register_log_syscalls(syscall_table);
    linux_register_io_uring_syscalls(syscall_table);
    linux_register_credential_syscalls(syscall_table);
    linux_register_inotify_syscalls(syscall_table);
    linux_register_namespace_syscalls(syscall_table);
    for (size_t index = 0; index < sizeof(lock_free_syscalls) / sizeof(lock_free_syscalls[0]); index++)
        syscall_lock_free[lock_free_syscalls[index]] = 1;
    linux_signal_initialize();

    serial_puts("[SYSCALL] Linux syscall interface initialized.\n");
}
