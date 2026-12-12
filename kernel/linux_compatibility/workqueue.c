/* kernel/linux_compatibility/workqueue.c — workqueues with one lazily started worker thread each. */
#include <linux/workqueue.h>
#include <linux/slab.h>
#include <linux/sched.h>
#include <linux/sprintf.h>
#include <linux/bug.h>
#include "internal.h"

#define WORKQUEUE_NAME_SIZE 24

struct workqueue_struct {
    struct list_head    pending;
    struct work_struct *running;
    struct task_struct *worker;
    struct list_head    entry;
    char                name[WORKQUEUE_NAME_SIZE];
};

static LIST_HEAD(all_workqueues);

struct workqueue_struct *system_wq;
struct workqueue_struct *system_percpu_wq;
struct workqueue_struct *system_highpri_wq;
struct workqueue_struct *system_long_wq;
struct workqueue_struct *system_unbound_wq;
struct workqueue_struct *system_dfl_wq;
struct workqueue_struct *system_freezable_wq;
struct workqueue_struct *system_power_efficient_wq;
struct workqueue_struct *system_freezable_power_efficient_wq;

/* Woken whenever a work item finishes, so flush_work and flush_workqueue can re-check. */
static DECLARE_WAIT_QUEUE_HEAD(work_finished);

static void worker_main(void *argument)
{
    struct workqueue_struct *queue = argument;
    for (;;) {
        __set_current_state(TASK_INTERRUPTIBLE);
        struct work_struct *work = list_first_entry_or_null(&queue->pending, struct work_struct, entry);
        if (!work) {
            schedule();
            continue;
        }
        __set_current_state(TASK_RUNNING);
        list_del_init(&work->entry);
        clear_bit(WORK_STRUCT_PENDING_BIT, work_data_bits(work));
        queue->running = work;
        work->func(work);
        queue->running = NULL;
        wake_up_all(&work_finished);
    }
}

static void workqueue_insert(struct workqueue_struct *queue, struct work_struct *work)
{
    list_add_tail(&work->entry, &queue->pending);
    if (!queue->worker) {
        queue->worker = linux_compatibility_task_start(worker_main, queue, queue->name);
        BUG_ON(!queue->worker);
    } else {
        wake_up_process(queue->worker);
    }
}

struct workqueue_struct *alloc_workqueue_noprof(const char *format, unsigned int flags, int max_active, ...)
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
    INIT_LIST_HEAD(&queue->pending);
    list_add_tail(&queue->entry, &all_workqueues);
    return queue;
}

static bool workqueue_idle(struct workqueue_struct *queue)
{
    return list_empty(&queue->pending) && !queue->running;
}

void __flush_workqueue(struct workqueue_struct *queue)
{
    wait_event(work_finished, workqueue_idle(queue));
}

/* Destroying a queue with a started worker would leak the thread; drivers destroy theirs only on unload, which the shim never does. */
void destroy_workqueue(struct workqueue_struct *queue)
{
    __flush_workqueue(queue);
    WARN_ON(queue->worker);
    if (queue->worker)
        return;
    list_del(&queue->entry);
    kfree(queue);
}

bool queue_work_on(int cpu, struct workqueue_struct *queue, struct work_struct *work)
{
    (void)cpu;
    if (test_and_set_bit(WORK_STRUCT_PENDING_BIT, work_data_bits(work)))
        return false;
    workqueue_insert(queue, work);
    return true;
}

bool cancel_work(struct work_struct *work)
{
    if (!test_and_clear_bit(WORK_STRUCT_PENDING_BIT, work_data_bits(work)))
        return false;
    list_del_init(&work->entry);
    return true;
}

static bool work_running(struct work_struct *work)
{
    struct workqueue_struct *queue;
    list_for_each_entry(queue, &all_workqueues, entry)
        if (queue->running == work)
            return true;
    return false;
}

static bool work_idle(struct work_struct *work)
{
    return !work_pending(work) && !work_running(work);
}

bool flush_work(struct work_struct *work)
{
    bool was_busy = !work_idle(work);
    wait_event(work_finished, work_idle(work));
    return was_busy;
}

bool cancel_work_sync(struct work_struct *work)
{
    bool was_pending = cancel_work(work);
    flush_work(work);
    return was_pending;
}

void delayed_work_timer_fn(struct timer_list *timer)
{
    struct delayed_work *delayed = timer_container_of(delayed, timer, timer);
    workqueue_insert(delayed->wq, &delayed->work);
}

bool queue_delayed_work_on(int cpu, struct workqueue_struct *queue, struct delayed_work *delayed, unsigned long delay)
{
    (void)cpu;
    if (test_and_set_bit(WORK_STRUCT_PENDING_BIT, work_data_bits(&delayed->work)))
        return false;
    if (!delay) {
        workqueue_insert(queue, &delayed->work);
        return true;
    }
    delayed->wq = queue;
    mod_timer(&delayed->timer, jiffies + delay);
    return true;
}

bool cancel_delayed_work(struct delayed_work *delayed)
{
    bool timer_was_pending = timer_delete(&delayed->timer);
    if (timer_was_pending) {
        clear_bit(WORK_STRUCT_PENDING_BIT, work_data_bits(&delayed->work));
        return true;
    }
    return cancel_work(&delayed->work);
}

bool cancel_delayed_work_sync(struct delayed_work *delayed)
{
    bool was_pending = cancel_delayed_work(delayed);
    flush_work(&delayed->work);
    return was_pending;
}

bool mod_delayed_work_on(int cpu, struct workqueue_struct *queue, struct delayed_work *delayed, unsigned long delay)
{
    bool was_pending = cancel_delayed_work(delayed);
    queue_delayed_work_on(cpu, queue, delayed, delay);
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
    system_freezable_wq = alloc_workqueue("events_freezable", WQ_FREEZABLE, 0);
    system_power_efficient_wq = alloc_workqueue("events_power_efficient", WQ_POWER_EFFICIENT, 0);
    BUG_ON(!system_wq || !system_highpri_wq || !system_long_wq || !system_unbound_wq || !system_freezable_wq ||
           !system_power_efficient_wq);
    system_percpu_wq = system_wq;
    system_dfl_wq = system_unbound_wq;
    system_freezable_power_efficient_wq = system_freezable_wq;
}
