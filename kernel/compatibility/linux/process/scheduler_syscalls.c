/* kernel/compatibility/linux/process/scheduler_syscalls.c — sched_yield, CPU affinity, getcpu, nice; interrupt-time signal hooks (see docs/kernel/scheduler.md). */
#include "task.h"
#include "process_lock.h"
#include "compatibility/linux/io_uring/io_uring.h"
#include "sched/sched.h"
#include <stddef.h>

#define CPU_MASK_BYTES     8      /* cpumask_size() for up to 64 CPUs */
#define PRIO_PROCESS       0
#define NICE_TO_PRIORITY   20     /* getpriority returns 20 - nice so the value is never negative */

static int64_t sys_sched_yield(void) {
    sched_yield();
    return 0;
}

/* pid 0 is the calling thread; other IDs name a thread, as in Linux. Under the process lock, which keeps it alive. */
static thread_t *target_thread(int32_t pid) {
    if (pid < 0) return NULL;
    if (pid == 0) return sched_current();
    linux_thread_t *thread = linux_thread_find((int32_t)pid);
    return thread ? thread->thread : NULL;
}

/* Linux check_same_owner: the caller's effective UID is the target's real or effective UID, else CAP_SYS_NICE. */
static int same_owner_or_nice_capable(const thread_t *thread) {
    const credentials_t *caller = current_credentials(), *owner = thread->linux_thread->credentials;
    return caller->euid == owner->euid || caller->euid == owner->uid || credentials_capable(caller, CAP_SYS_NICE);
}

static int64_t sys_sched_setaffinity(int32_t pid, uint64_t size, uint64_t mask_address) {
    if (size < sizeof(uint8_t)) return -EINVAL;
    uint64_t length = size < CPU_MASK_BYTES ? size : CPU_MASK_BYTES;
    uint64_t mask = 0;
    if (copy_from_user(&mask, mask_address, length) < 0) return -EFAULT;
    process_lock_acquire();
    thread_t *thread = target_thread(pid);
    int64_t result = !thread ? -ESRCH : !same_owner_or_nice_capable(thread) ? -EPERM : sched_set_affinity(thread, mask) < 0 ? -EINVAL : 0;
    process_lock_release();
    return result;
}

static int64_t sys_sched_getaffinity(int32_t pid, uint64_t size, uint64_t mask_address) {
    if (size < CPU_MASK_BYTES || (size & (sizeof(uint64_t) - 1))) return -EINVAL;
    process_lock_acquire();
    thread_t *thread = target_thread(pid);
    uint64_t mask = thread ? sched_thread_cpus(thread) : 0;
    process_lock_release();
    if (!thread) return -ESRCH;
    return copy_to_user(mask_address, &mask, CPU_MASK_BYTES) < 0 ? -EFAULT : CPU_MASK_BYTES;
}

static int64_t sys_getcpu(uint64_t cpu_address, uint64_t node_address) {
    int failed = 0;   /* Linux stores both and then reports any fault */
    if (cpu_address) failed |= put_user((uint32_t)sched_current_cpu(), cpu_address) < 0;
    if (node_address) failed |= put_user((uint32_t)0, node_address) < 0;
    return failed ? -EFAULT : 0;
}

static int64_t sys_getpriority(int32_t which, int32_t who) {
    if (which != PRIO_PROCESS) return -EINVAL;
    process_lock_acquire();
    thread_t *thread = target_thread(who);
    int64_t result = thread ? NICE_TO_PRIORITY - thread->nice : -ESRCH;
    process_lock_release();
    return result;
}

/* Linux can_nice: lowering the nice value to nice needs 20 - nice <= RLIMIT_NICE or CAP_SYS_NICE. */
static int nice_lowering_allowed(int32_t nice) {
    uint64_t limit = linux_current_process()->resource_limits[RLIMIT_NICE].rlim_cur;
    return (limit == RLIM_INFINITY || (uint64_t)(20 - nice) <= limit) || credentials_capable(current_credentials(), CAP_SYS_NICE);
}

/* Linux set_one_prio: another user's thread needs CAP_SYS_NICE (EPERM), a lower nice value the RLIMIT_NICE room (EACCES). */
static int64_t priority_set(thread_t *thread, int32_t nice) {
    const credentials_t *caller = current_credentials(), *owner = thread->linux_thread->credentials;
    if (owner->uid != caller->euid && owner->euid != caller->euid && !credentials_capable(caller, CAP_SYS_NICE)) return -EPERM;
    if (nice < thread->nice && !nice_lowering_allowed(nice)) return -EACCES;
    sched_set_nice(thread, nice);
    return 0;
}

static int64_t sys_setpriority(int32_t which, int32_t who, int32_t nice) {
    if (which != PRIO_PROCESS) return -EINVAL;
    if (nice < SCHED_NICE_MINIMUM) nice = SCHED_NICE_MINIMUM;
    if (nice > SCHED_NICE_MAXIMUM) nice = SCHED_NICE_MAXIMUM;
    process_lock_acquire();
    thread_t *thread = target_thread(who);
    int64_t result = thread ? priority_set(thread, nice) : -ESRCH;
    process_lock_release();
    return result;
}

/* Racy on purpose: a signal that arrives just after the check is seen at the next return to user mode. */
static int user_return_pending(thread_t *thread) {
    linux_thread_t *linux = thread->linux_thread;
    return linux && (linux->killed || linux->process->group_exiting || signal_deliverable(linux) ||
                     accounting_cpu_limit_state(linux->process) != CPU_LIMIT_NONE ||
                     io_uring_task_work_pending(linux->process));
}

void linux_register_scheduler_syscalls(syscall_fn_t *table) {
    SYSCALL(table, 24,  sys_sched_yield);
    SYSCALL(table, 140, sys_getpriority);
    SYSCALL(table, 141, sys_setpriority);
    SYSCALL(table, 203, sys_sched_setaffinity);
    SYSCALL(table, 204, sys_sched_getaffinity);
    SYSCALL(table, 309, sys_getcpu);
    sched_set_user_return_hooks(user_return_pending, linux_return_to_user);
}
