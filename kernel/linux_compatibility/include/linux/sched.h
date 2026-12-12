/* linux/sched.h — tasks: each Linux-driver thread is an OcarinaOs kernel thread with a task_struct. */
#pragma once
#include <linux/types.h>
#include <linux/limits.h>
#include <linux/compiler_types.h>
#include <asm/barrier.h>

#define TASK_RUNNING          0x0000
#define TASK_INTERRUPTIBLE    0x0001
#define TASK_UNINTERRUPTIBLE  0x0002
#define TASK_WAKEKILL         0x0100
#define TASK_KILLABLE         (TASK_WAKEKILL | TASK_UNINTERRUPTIBLE)
#define TASK_IDLE             (TASK_UNINTERRUPTIBLE | 0x0400)
#define TASK_NORMAL           (TASK_INTERRUPTIBLE | TASK_UNINTERRUPTIBLE)
#define TASK_COMM_LEN         16
#define MAX_SCHEDULE_TIMEOUT  LONG_MAX

struct task_struct {
    volatile unsigned int __state;
    void *kernel_thread;
    void (*entry)(void *argument);
    void *argument;
    char  comm[TASK_COMM_LEN];
};

struct task_struct *get_current(void);
#define current get_current()

#define __set_current_state(state_value) WRITE_ONCE(current->__state, (state_value))
#define set_current_state(state_value)   smp_store_mb(current->__state, (state_value))

struct task_struct *linux_compatibility_task_start(void (*entry)(void *argument), void *argument, const char *name);
void schedule(void);
long schedule_timeout(long timeout);
int  wake_up_process(struct task_struct *task);
void yield(void);
int  _cond_resched(void);
#define cond_resched() _cond_resched()

static inline long schedule_timeout_uninterruptible(long timeout)
{
    __set_current_state(TASK_UNINTERRUPTIBLE);
    return schedule_timeout(timeout);
}

static inline long schedule_timeout_interruptible(long timeout)
{
    __set_current_state(TASK_INTERRUPTIBLE);
    return schedule_timeout(timeout);
}

static inline long schedule_timeout_killable(long timeout)
{
    __set_current_state(TASK_KILLABLE);
    return schedule_timeout(timeout);
}

static inline int signal_pending(struct task_struct *task)
{
    (void)task;
    return 0;
}

static inline int fatal_signal_pending(struct task_struct *task)
{
    (void)task;
    return 0;
}
