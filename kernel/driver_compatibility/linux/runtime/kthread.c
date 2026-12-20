/* kernel/driver_compatibility/linux/runtime/kthread.c — kthread_* over shim tasks (see docs/drivers/linux-driver-compatibility.md). */
#include <linux/kthread.h>
#include <linux/sched.h>
#include <linux/completion.h>
#include <linux/bitops.h>
#include <linux/slab.h>
#include <linux/err.h>
#include <linux/sprintf.h>
#include "driver_compatibility/linux/internal.h"
#include <linux/string.h>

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

/* Workqueue workers keep their queue in worker_private, as Linux keeps the worker there. */
static struct shim_kthread *current_kthread(void)
{
    return current->flags & PF_WQ_WORKER ? NULL : current->worker_private;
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
    WRITE_ONCE(task->__state, TASK_UNINTERRUPTIBLE);   // the Linux lock keeps the new thread from running before this
    return task;
}

bool kthread_should_stop(void)
{
    return current_kthread() && test_bit(KTHREAD_SHOULD_STOP, &current_kthread()->flags);
}

bool kthread_should_park(void)
{
    return current_kthread() && test_bit(KTHREAD_SHOULD_PARK, &current_kthread()->flags);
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

void __kthread_init_worker(struct kthread_worker *worker, const char *name, struct lock_class_key *key)
{
    (void)name;
    (void)key;
    memset(worker, 0, sizeof(*worker));
    raw_spin_lock_init(&worker->lock);
    INIT_LIST_HEAD(&worker->work_list);
    INIT_LIST_HEAD(&worker->delayed_work_list);
}

/* kernel/kthread.c kthread_worker_fn: runs the worker's queue in order until kthread_stop. */
static int kthread_worker_main(void *argument)
{
    struct kthread_worker *worker = argument;
    for (;;) {
        linux_compatibility_set_current_state(TASK_INTERRUPTIBLE);
        if (kthread_should_stop())
            break;
        struct kthread_work *work = list_first_entry_or_null(&worker->work_list, struct kthread_work, node);
        if (!work) {
            schedule();
            continue;
        }
        __set_current_state(TASK_RUNNING);
        list_del_init(&work->node);
        worker->current_work = work;
        work->func(work);
        worker->current_work = NULL;
    }
    __set_current_state(TASK_RUNNING);
    return 0;
}

struct kthread_worker *kthread_create_worker_on_node(unsigned int flags, int node, const char name_format[], ...)
{
    char name[TASK_COMM_LEN];
    va_list arguments;
    va_start(arguments, name_format);
    vsnprintf(name, sizeof(name), name_format, arguments);
    va_end(arguments);
    struct kthread_worker *worker = kzalloc(sizeof(*worker), GFP_KERNEL);
    if (!worker)
        return ERR_PTR(-ENOMEM);
    kthread_init_worker(worker);
    worker->flags = flags;
    struct task_struct *task = kthread_create_on_node(kthread_worker_main, worker, node, "%s", name);
    if (IS_ERR(task)) {
        kfree(worker);
        return ERR_CAST(task);
    }
    worker->task = task;
    wake_up_process(task);
    return worker;
}

static void kthread_work_insert(struct kthread_worker *worker, struct kthread_work *work, struct list_head *position)
{
    list_add_tail(&work->node, position);
    work->worker = worker;
    wake_up_process(worker->task);
}

bool kthread_queue_work(struct kthread_worker *worker, struct kthread_work *work)
{
    if (!list_empty(&work->node) || work->canceling)
        return false;
    kthread_work_insert(worker, work, &worker->work_list);
    return true;
}

struct kthread_flush {
    struct kthread_work work;
    struct completion   done;
};

static void kthread_flush_run(struct kthread_work *work)
{
    complete(&container_of(work, struct kthread_flush, work)->done);
}

/* A flush item queued right behind work (or first, when work is running) completes once work has finished. */
void kthread_flush_work(struct kthread_work *work)
{
    struct kthread_worker *worker = work->worker;
    struct kthread_flush flush = { .work = KTHREAD_WORK_INIT(flush.work, kthread_flush_run) };
    init_completion(&flush.done);
    if (!worker)
        return;
    if (!list_empty(&work->node))
        kthread_work_insert(worker, &flush.work, work->node.next);
    else if (worker->current_work == work)
        kthread_work_insert(worker, &flush.work, worker->work_list.next);
    else
        return;
    wait_for_completion(&flush.done);
}

void kthread_flush_worker(struct kthread_worker *worker)
{
    struct kthread_flush flush = { .work = KTHREAD_WORK_INIT(flush.work, kthread_flush_run) };
    init_completion(&flush.done);
    kthread_queue_work(worker, &flush.work);
    wait_for_completion(&flush.done);
}

bool kthread_cancel_work_sync(struct kthread_work *work)
{
    struct kthread_worker *worker = work->worker;
    if (!worker)
        return false;
    bool pending = !list_empty(&work->node);
    list_del_init(&work->node);
    if (worker->current_work == work) {
        work->canceling++;
        kthread_flush_work(work);
        work->canceling--;
    }
    return pending;
}

void kthread_destroy_worker(struct kthread_worker *worker)
{
    kthread_flush_worker(worker);
    kthread_stop(worker->task);
    WARN_ON(!list_empty(&worker->work_list));
    kfree(worker);
}
