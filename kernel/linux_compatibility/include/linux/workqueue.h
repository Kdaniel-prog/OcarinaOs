/* linux/workqueue.h — deferred work, run by one OcarinaOs kernel thread per workqueue. */
#pragma once
#include <linux/types.h>
#include <linux/list.h>
#include <linux/timer.h>
#include <linux/compiler_types.h>

struct work_struct;
struct workqueue_struct;
typedef void (*work_func_t)(struct work_struct *work);

struct work_struct {
    unsigned long            pending;
    struct list_head         entry;
    work_func_t              func;
    struct workqueue_struct *queue;
};

struct delayed_work {
    struct work_struct       work;
    struct timer_list        timer;
    struct workqueue_struct *wq;
};

#define WQ_UNBOUND         (1 << 1)
#define WQ_FREEZABLE       (1 << 2)
#define WQ_MEM_RECLAIM     (1 << 3)
#define WQ_HIGHPRI         (1 << 4)
#define WQ_CPU_INTENSIVE   (1 << 5)
#define WQ_SYSFS           (1 << 6)
#define WQ_POWER_EFFICIENT (1 << 7)
#define __WQ_ORDERED       (1 << 17)
#define WQ_MAX_ACTIVE      512

#define __WORK_INITIALIZER(name, function) { .pending = 0, .entry = LIST_HEAD_INIT((name).entry), \
    .func = (function), .queue = NULL }
#define DECLARE_WORK(name, function) struct work_struct name = __WORK_INITIALIZER(name, function)
#define INIT_WORK(work, function) do { (work)->pending = 0; INIT_LIST_HEAD(&(work)->entry); \
    (work)->func = (function); (work)->queue = NULL; } while (0)
#define INIT_WORK_ONSTACK(work, function) INIT_WORK(work, function)
#define destroy_work_on_stack(work) do { (void)(work); } while (0)

void delayed_work_timer_fn(struct timer_list *timer);
#define INIT_DELAYED_WORK(delayed, function) do { INIT_WORK(&(delayed)->work, function); \
    timer_setup(&(delayed)->timer, delayed_work_timer_fn, 0); (delayed)->wq = NULL; } while (0)
#define INIT_DEFERRABLE_WORK(delayed, function) INIT_DELAYED_WORK(delayed, function)
#define DECLARE_DELAYED_WORK(name, function) struct delayed_work name = { \
    .work = __WORK_INITIALIZER((name).work, function), \
    .timer = __TIMER_INITIALIZER((name).timer, delayed_work_timer_fn, 0) }

static inline struct delayed_work *to_delayed_work(struct work_struct *work)
{
    return container_of(work, struct delayed_work, work);
}

#define work_pending(work)               (READ_ONCE((work)->pending) != 0)
#define delayed_work_pending(delayed)    work_pending(&(delayed)->work)

extern struct workqueue_struct *system_wq;
extern struct workqueue_struct *system_highpri_wq;
extern struct workqueue_struct *system_long_wq;
extern struct workqueue_struct *system_unbound_wq;

__printf(1, 4) struct workqueue_struct *alloc_workqueue(const char *format, unsigned int flags, int max_active, ...);
#define alloc_ordered_workqueue(format, flags, ...) \
    alloc_workqueue(format, WQ_UNBOUND | __WQ_ORDERED | (flags), 1, ##__VA_ARGS__)
#define create_workqueue(name)              alloc_workqueue("%s", WQ_MEM_RECLAIM, 1, (name))
#define create_singlethread_workqueue(name) alloc_ordered_workqueue("%s", WQ_MEM_RECLAIM, (name))
void destroy_workqueue(struct workqueue_struct *queue);

bool queue_work(struct workqueue_struct *queue, struct work_struct *work);
bool queue_delayed_work(struct workqueue_struct *queue, struct delayed_work *delayed, unsigned long delay);
bool mod_delayed_work(struct workqueue_struct *queue, struct delayed_work *delayed, unsigned long delay);
bool cancel_work_sync(struct work_struct *work);
bool cancel_work(struct work_struct *work);
bool cancel_delayed_work(struct delayed_work *delayed);
bool cancel_delayed_work_sync(struct delayed_work *delayed);
bool flush_work(struct work_struct *work);
bool flush_delayed_work(struct delayed_work *delayed);
void flush_workqueue(struct workqueue_struct *queue);

#define queue_work_on(cpu, queue, work)                    queue_work(queue, work)
#define queue_delayed_work_on(cpu, queue, delayed, delay)  queue_delayed_work(queue, delayed, delay)
#define schedule_work(work)                                queue_work(system_wq, work)
#define schedule_delayed_work(delayed, delay)              queue_delayed_work(system_wq, delayed, delay)
#define drain_workqueue(queue)                             flush_workqueue(queue)
