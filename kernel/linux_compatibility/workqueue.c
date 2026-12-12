/* kernel/linux_compatibility/workqueue.c — workqueues: one lazily started worker thread per queue, items run in order. */
#include <linux/workqueue.h>
#include <linux/wait.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/sprintf.h>
#include <linux/atomic.h>
#include "internal.h"

#define WORKQUEUE_NAME_LENGTH 32

struct workqueue_struct {
    char                   name[WORKQUEUE_NAME_LENGTH];
    spinlock_t             lock;
    struct list_head       pending;
    struct work_struct    *running;
    struct task_struct    *worker;
    bool                   stopping;
    struct wait_queue_head work_available;
    struct wait_queue_head idle;
};

struct workqueue_struct *system_wq;
struct workqueue_struct *system_highpri_wq;
struct workqueue_struct *system_long_wq;
struct workqueue_struct *system_unbound_wq;

static struct work_struct *worker_take_next(struct workqueue_struct *queue)
{
    unsigned long flags;
    struct work_struct *work = NULL;
    spin_lock_irqsave(&queue->lock, flags);
    if (!list_empty(&queue->pending)) {
        work = list_first_entry(&queue->pending, struct work_struct, entry);
        list_del_init(&work->entry);
        WRITE_ONCE(work->pending, 0);
        queue->running = work;
    }
    spin_unlock_irqrestore(&queue->lock, flags);
    return work;
}

static void worker_main(void *argument)
{
    struct workqueue_struct *queue = argument;
    for (;;) {
        wait_event(queue->work_available, !list_empty(&queue->pending) || READ_ONCE(queue->stopping));
        struct work_struct *work = worker_take_next(queue);
        if (!work)
            break;
        work->func(work);
        WRITE_ONCE(queue->running, NULL);
        wake_up_all(&queue->idle);
    }
    kfree(queue);
}

static void workqueue_insert(struct workqueue_struct *queue, struct work_struct *work)
{
    unsigned long flags;
    spin_lock_irqsave(&queue->lock, flags);
    work->queue = queue;
    list_add_tail(&work->entry, &queue->pending);
    if (!queue->worker)
        queue->worker = linux_compatibility_task_start(worker_main, queue, queue->name);
    spin_unlock_irqrestore(&queue->lock, flags);
    wake_up(&queue->work_available);
}

struct workqueue_struct *alloc_workqueue(const char *format, unsigned int flags, int max_active, ...)
{
    (void)flags;
    (void)max_active;
    struct workqueue_struct *queue = kzalloc(sizeof(*queue), GFP_KERNEL);
    if (!queue)
        return NULL;
    va_list arguments;
    va_start(arguments, max_active);
    vsnprintf(queue->name, sizeof(queue->name), format, arguments);
    va_end(arguments);
    spin_lock_init(&queue->lock);
    INIT_LIST_HEAD(&queue->pending);
    init_waitqueue_head(&queue->work_available);
    init_waitqueue_head(&queue->idle);
    return queue;
}

void flush_workqueue(struct workqueue_struct *queue)
{
    wait_event(queue->idle, list_empty(&queue->pending) && !READ_ONCE(queue->running));
}

void destroy_workqueue(struct workqueue_struct *queue)
{
    flush_workqueue(queue);
    if (!queue->worker) {
        kfree(queue);
        return;
    }
    WRITE_ONCE(queue->stopping, true);
    wake_up(&queue->work_available);
}

bool queue_work(struct workqueue_struct *queue, struct work_struct *work)
{
    if (xchg(&work->pending, 1))
        return false;
    workqueue_insert(queue, work);
    return true;
}

bool cancel_work(struct work_struct *work)
{
    struct workqueue_struct *queue = work->queue;
    unsigned long flags;
    bool cancelled = false;
    if (!queue)
        return false;
    spin_lock_irqsave(&queue->lock, flags);
    if (!list_empty(&work->entry)) {
        list_del_init(&work->entry);
        WRITE_ONCE(work->pending, 0);
        cancelled = true;
    }
    spin_unlock_irqrestore(&queue->lock, flags);
    return cancelled;
}

bool flush_work(struct work_struct *work)
{
    struct workqueue_struct *queue = work->queue;
    if (!queue)
        return false;
    wait_event(queue->idle, list_empty(&work->entry) && READ_ONCE(queue->running) != work);
    return true;
}

bool cancel_work_sync(struct work_struct *work)
{
    bool cancelled = cancel_work(work);
    flush_work(work);
    return cancelled;
}

void delayed_work_timer_fn(struct timer_list *timer)
{
    struct delayed_work *delayed = from_timer(delayed, timer, timer);
    workqueue_insert(delayed->wq, &delayed->work);
}

bool queue_delayed_work(struct workqueue_struct *queue, struct delayed_work *delayed, unsigned long delay)
{
    if (xchg(&delayed->work.pending, 1))
        return false;
    delayed->wq = queue;
    delayed->work.queue = queue;
    if (delay == 0)
        workqueue_insert(queue, &delayed->work);
    else
        mod_timer(&delayed->timer, jiffies + delay);
    return true;
}

bool cancel_delayed_work(struct delayed_work *delayed)
{
    if (timer_delete(&delayed->timer)) {
        WRITE_ONCE(delayed->work.pending, 0);
        return true;
    }
    return cancel_work(&delayed->work);
}

bool cancel_delayed_work_sync(struct delayed_work *delayed)
{
    bool cancelled = cancel_delayed_work(delayed);
    flush_work(&delayed->work);
    return cancelled;
}

bool mod_delayed_work(struct workqueue_struct *queue, struct delayed_work *delayed, unsigned long delay)
{
    bool was_pending = cancel_delayed_work(delayed);
    queue_delayed_work(queue, delayed, delay);
    return was_pending;
}

bool flush_delayed_work(struct delayed_work *delayed)
{
    if (timer_delete(&delayed->timer))
        workqueue_insert(delayed->wq, &delayed->work);
    return flush_work(&delayed->work);
}

void linux_compatibility_workqueues_initialize(void)
{
    system_wq = alloc_workqueue("events", 0, 0);
    system_highpri_wq = alloc_workqueue("events_highpri", WQ_HIGHPRI, 0);
    system_long_wq = alloc_workqueue("events_long", 0, 0);
    system_unbound_wq = alloc_workqueue("events_unbound", WQ_UNBOUND, 0);
}
