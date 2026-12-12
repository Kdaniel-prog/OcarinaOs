/* kernel/linux/scheduler_syscalls.c — sched_yield, CPU affinity, getcpu, nice; interrupt-time signal hooks (see docs/scheduler.md). */
#include "task.h"
#include "../../kernel/sched/sched.h"
#include <stddef.h>

#define CPU_MASK_BYTES     8      /* cpumask_size() for up to 64 CPUs */
#define PRIO_PROCESS       0
#define NICE_TO_PRIORITY   20     /* getpriority returns 20 - nice so the value is never negative */

static int64_t sys_sched_yield(void) {
    sched_yield();
    return 0;
}

/* pid 0 is the calling thread; other IDs name a thread, as in Linux. */
static thread_t *target_thread(int64_t pid) {
    if (pid < 0) return NULL;
    if (pid == 0) return sched_current();
    linux_thread_t *thread = linux_thread_find((int32_t)pid);
    return thread ? thread->thread : NULL;
}

static int64_t sys_sched_setaffinity(int64_t pid, uint64_t size, uint64_t mask_address) {
    if (size < sizeof(uint8_t)) return -EINVAL;
    uint64_t length = size < CPU_MASK_BYTES ? size : CPU_MASK_BYTES;
    if (!user_range_valid(mask_address, length)) return -EFAULT;
    thread_t *thread = target_thread(pid);
    if (!thread) return -ESRCH;
    uint64_t mask = 0;
    memory_copy(&mask, (const void *)mask_address, length);
    return sched_set_affinity(thread, mask) < 0 ? -EINVAL : 0;
}

static int64_t sys_sched_getaffinity(int64_t pid, uint64_t size, uint64_t mask_address) {
    if (size < CPU_MASK_BYTES) return -EINVAL;
    if (!user_range_valid(mask_address, CPU_MASK_BYTES)) return -EFAULT;
    thread_t *thread = target_thread(pid);
    if (!thread) return -ESRCH;
    uint64_t mask = thread->affinity_mask & sched_online_cpu_mask();
    memory_copy((void *)mask_address, &mask, CPU_MASK_BYTES);
    return CPU_MASK_BYTES;
}

static int64_t sys_getcpu(uint64_t cpu_address, uint64_t node_address) {
    if (cpu_address && !user_range_valid(cpu_address, sizeof(uint32_t))) return -EFAULT;
    if (node_address && !user_range_valid(node_address, sizeof(uint32_t))) return -EFAULT;
    if (cpu_address) *(uint32_t *)cpu_address = sched_current_cpu();
    if (node_address) *(uint32_t *)node_address = 0;
    return 0;
}

static int64_t sys_getpriority(int64_t which, int64_t who) {
    if (which != PRIO_PROCESS) return -EINVAL;
    thread_t *thread = target_thread(who);
    if (!thread) return -ESRCH;
    return NICE_TO_PRIORITY - thread->nice;
}

static int64_t sys_setpriority(int64_t which, int64_t who, int64_t nice) {
    if (which != PRIO_PROCESS) return -EINVAL;
    thread_t *thread = target_thread(who);
    if (!thread) return -ESRCH;
    sched_set_nice(thread, (int)nice);
    return 0;
}

/* Racy on purpose: a signal that arrives just after the check is seen at the next return to user mode. */
static int user_return_pending(thread_t *thread) {
    linux_thread_t *linux = thread->linux_thread;
    return linux && (linux->killed || linux->process->group_exiting || signal_deliverable(linux));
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
