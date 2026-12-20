/* kernel/driver_compatibility/linux/runtime/workqueue.c — workqueues with one lazily started worker thread each. */
#include <linux/workqueue.h>
#include <linux/slab.h>
#include <linux/sched.h>
#include <linux/sprintf.h>
#include <linux/printk.h>
#include "driver_compatibility/linux/internal.h"

#define WORKQUEUE_NAME_SIZE 24

struct workqueue_struct {
    struct list_head    pending;
    struct work_struct *running;
    struct task_struct *worker;
    bool                stopping;      /* destroy_workqueue: the worker exits once the queue is empty */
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
    current->flags |= PF_WQ_WORKER;
    current->worker_private = queue;
    for (;;) {
        linux_compatibility_set_current_state(TASK_INTERRUPTIBLE);
        struct work_struct *work = list_first_entry_or_null(&queue->pending, struct work_struct, entry);
        if (!work && queue->stopping)
            break;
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
    __set_current_state(TASK_RUNNING);
    queue->worker = NULL;
    wake_up_all(&work_finished);
}

struct work_struct *current_work(void)
{
    if (!(current->flags & PF_WQ_WORKER))
        return NULL;
    return ((struct workqueue_struct *)current->worker_private)->running;
}

/* A queue whose worker cannot start hands its work to system_wq; false only when not even that is possible. */
static bool workqueue_insert(struct workqueue_struct *queue, struct work_struct *work)
{
    if (!queue->worker)
        queue->worker = linux_compatibility_task_start(worker_main, queue, queue->name);
    if (!queue->worker) {
        if (queue != system_wq)
            return workqueue_insert(system_wq, work);
        pr_warn("workqueue %s: no worker thread, %ps dropped\n", queue->name, work->func);
        clear_bit(WORK_STRUCT_PENDING_BIT, work_data_bits(work));
        return false;
    }
    list_add_tail(&work->entry, &queue->pending);
    wake_up_process(queue->worker);
    return true;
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

static bool workqueue_worker_gone(struct workqueue_struct *queue)
{
    return !queue->worker;
}

/* Lets the worker finish the queued work and exit; the bridge frees its thread. */
void destroy_workqueue(struct workqueue_struct *queue)
{
    queue->stopping = true;
    if (queue->worker)
        wake_up_process(queue->worker);
    wait_event(work_finished, workqueue_worker_gone(queue));
    list_del(&queue->entry);
    kfree(queue);
}

/* disable_work counts in the off-queue bits, as in Linux; INIT_WORK clears them. */
static bool work_disabled(struct work_struct *work)
{
    return atomic_long_read(&work->data) & WORK_OFFQ_DISABLE_MASK;
}

bool queue_work_on(int cpu, struct workqueue_struct *queue, struct work_struct *work)
{
    (void)cpu;
    if (work_disabled(work))
        return false;
    if (test_and_set_bit(WORK_STRUCT_PENDING_BIT, work_data_bits(work)))
        return false;
    return workqueue_insert(queue, work);
}

bool queue_work_node(int node, struct workqueue_struct *queue, struct work_struct *work)
{
    (void)node;
    return queue_work_on(WORK_CPU_UNBOUND, queue, work);
}

/* Work that requeues itself keeps the queue busy, so waiting for an idle queue also drains it. */
void drain_workqueue(struct workqueue_struct *queue)
{
    __flush_workqueue(queue);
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
    if (work_disabled(&delayed->work))
        return false;
    if (test_and_set_bit(WORK_STRUCT_PENDING_BIT, work_data_bits(&delayed->work)))
        return false;
    if (!delay)
        return workqueue_insert(queue, &delayed->work);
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

bool disable_work(struct work_struct *work)
{
    bool was_pending = cancel_work(work);
    atomic_long_add(1UL << WORK_OFFQ_DISABLE_SHIFT, &work->data);
    return was_pending;
}

bool disable_work_sync(struct work_struct *work)
{
    bool was_pending = disable_work(work);
    flush_work(work);
    return was_pending;
}

bool disable_delayed_work(struct delayed_work *delayed)
{
    bool was_pending = cancel_delayed_work(delayed);
    atomic_long_add(1UL << WORK_OFFQ_DISABLE_SHIFT, &delayed->work.data);
    return was_pending;
}

bool disable_delayed_work_sync(struct delayed_work *delayed)
{
    bool was_pending = disable_delayed_work(delayed);
    flush_work(&delayed->work);
    return was_pending;
}

bool linux_compatibility_workqueues_initialize(void)
{
    system_wq = alloc_workqueue("events", 0, 0);
    system_highpri_wq = alloc_workqueue("events_highpri", WQ_HIGHPRI, 0);
    system_long_wq = alloc_workqueue("events_long", 0, 0);
    system_unbound_wq = alloc_workqueue("events_unbound", WQ_UNBOUND, 0);
    system_freezable_wq = alloc_workqueue("events_freezable", WQ_FREEZABLE, 0);
    system_power_efficient_wq = alloc_workqueue("events_power_efficient", WQ_POWER_EFFICIENT, 0);
    system_percpu_wq = system_wq;
    system_dfl_wq = system_unbound_wq;
    system_freezable_power_efficient_wq = system_freezable_wq;
    return system_wq && system_highpri_wq && system_long_wq && system_unbound_wq && system_freezable_wq &&
           system_power_efficient_wq;
}

/* ── Boot self-test: more workqueues than the old 16-thread limit, each with its own live worker ── */

#define SELF_TEST_WORKQUEUES 64

struct self_test_work {
    struct work_struct work;
    bool               ran;
};

static void self_test_work_run(struct work_struct *work)
{
    container_of(work, struct self_test_work, work)->ran = true;
}

bool linux_compatibility_workqueue_self_test(void)
{
    struct workqueue_struct **queues = kcalloc(SELF_TEST_WORKQUEUES, sizeof(*queues), GFP_KERNEL);
    struct self_test_work *works = kcalloc(SELF_TEST_WORKQUEUES, sizeof(*works), GFP_KERNEL);
    bool passed = queues && works;
    for (int index = 0; passed && index < SELF_TEST_WORKQUEUES; index++) {
        queues[index] = alloc_workqueue("self-test/%d", 0, 0, index);
        passed = queues[index] != NULL;
        if (passed) {
            INIT_WORK(&works[index].work, self_test_work_run);
            queue_work(queues[index], &works[index].work);
        }
    }
    for (int index = 0; queues && index < SELF_TEST_WORKQUEUES && queues[index]; index++) {
        flush_workqueue(queues[index]);
        passed = passed && works[index].ran && queues[index]->worker;
    }
    for (int index = 0; queues && index < SELF_TEST_WORKQUEUES && queues[index]; index++)
        destroy_workqueue(queues[index]);
    kfree(works);
    kfree(queues);
    return passed;
}
