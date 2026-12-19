/* kernel/driver_compatibility/linux/runtime/kthread.c — kthread_* over shim tasks (see docs/drivers/linux-driver-compatibility.md). */
#include <linux/kthread.h>
#include <linux/sched.h>
#include <linux/completion.h>
#include <linux/bitops.h>
#include <linux/slab.h>
#include <linux/err.h>
#include <linux/sprintf.h>
#include "driver_compatibility/linux/internal.h"

enum { KTHREAD_SHOULD_STOP, KTHREAD_SHOULD_PARK, KTHREAD_IS_PARKED };

/* Hangs off task->worker_private until kthread_stop frees it. */
struct shim_kthread {
    int              (*function)(void *data);
    void              *data;
    int                result;
    unsigned long      flags;
    struct completion  parked;
    struct completion  exited;
};

static struct shim_kthread *kthread_of(const struct task_struct *task)
{
    return task->worker_private;
}

/* The task is created asleep (state set by the creator) and runs once wake_up_process makes it TASK_RUNNING. */
static void kthread_entry(void *argument)
{
    struct shim_kthread *kthread = argument;
    while (READ_ONCE(current->__state) != TASK_RUNNING)
        schedule();
    if (!test_bit(KTHREAD_SHOULD_STOP, &kthread->flags))
        kthread->result = kthread->function(kthread->data);
    complete(&kthread->exited);
}

struct task_struct *kthread_create_on_node(int (*function)(void *data), void *data, int node, const char name_format[], ...)
{
    (void)node;
    char name[TASK_COMM_LEN];
    va_list arguments;
    va_start(arguments, name_format);
    vsnprintf(name, sizeof(name), name_format, arguments);
    va_end(arguments);
    struct shim_kthread *kthread = kzalloc(sizeof(*kthread), GFP_KERNEL);
    if (!kthread)
        return ERR_PTR(-ENOMEM);
    kthread->function = function;
    kthread->data = data;
    init_completion(&kthread->parked);
    init_completion(&kthread->exited);
    struct task_struct *task = linux_compatibility_task_start(kthread_entry, kthread, name);
    if (!task) {
        kfree(kthread);
        return ERR_PTR(-ENOMEM);
    }
    task->worker_private = kthread;
    WRITE_ONCE(task->__state, TASK_UNINTERRUPTIBLE);   // the shim lock keeps the new thread from running before this
    return task;
}

bool kthread_should_stop(void)
{
    return current->worker_private && test_bit(KTHREAD_SHOULD_STOP, &kthread_of(current)->flags);
}

bool kthread_should_park(void)
{
    return current->worker_private && test_bit(KTHREAD_SHOULD_PARK, &kthread_of(current)->flags);
}

void kthread_parkme(void)
{
    struct shim_kthread *kthread = kthread_of(current);
    for (;;) {
        linux_compatibility_set_current_state(TASK_UNINTERRUPTIBLE);
        if (!test_bit(KTHREAD_SHOULD_PARK, &kthread->flags))
            break;
        if (!test_and_set_bit(KTHREAD_IS_PARKED, &kthread->flags))
            complete(&kthread->parked);
        schedule();
    }
    __set_current_state(TASK_RUNNING);
    clear_bit(KTHREAD_IS_PARKED, &kthread->flags);
}

int kthread_park(struct task_struct *task)
{
    struct shim_kthread *kthread = kthread_of(task);
    if (WARN_ON(task == current))
        return -EBUSY;
    if (test_bit(KTHREAD_IS_PARKED, &kthread->flags))
        return 0;
    reinit_completion(&kthread->parked);
    set_bit(KTHREAD_SHOULD_PARK, &kthread->flags);
    wake_up_process(task);
    wait_for_completion(&kthread->parked);
    return 0;
}

void kthread_unpark(struct task_struct *task)
{
    struct shim_kthread *kthread = kthread_of(task);
    clear_bit(KTHREAD_SHOULD_PARK, &kthread->flags);
    if (test_bit(KTHREAD_IS_PARKED, &kthread->flags))
        wake_up_process(task);
}

/* A thread that ends itself (hidp's session) frees its state unless kthread_stop already waits for it. */
void kthread_exit(long result)
{
    struct shim_kthread *kthread = kthread_of(current);
    kthread->result = (int)result;
    if (test_bit(KTHREAD_SHOULD_STOP, &kthread->flags))
        complete(&kthread->exited);
    else
        kfree(kthread);
    linux_compatibility_task_exit();
}

/* The caller must keep the thread alive until here, as in Linux without get_task_struct. */
int kthread_stop(struct task_struct *task)
{
    struct shim_kthread *kthread = kthread_of(task);
    set_bit(KTHREAD_SHOULD_STOP, &kthread->flags);
    kthread_unpark(task);
    wake_up_process(task);
    wait_for_completion(&kthread->exited);
    int result = kthread->result;
    kfree(kthread);
    return result;
}
