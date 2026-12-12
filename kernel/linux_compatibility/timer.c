/* kernel/linux_compatibility/timer.c — timer_list, sleeping, delays and the event thread that runs timers and polled interrupts. */
#include <linux/timer.h>
#include <linux/delay.h>
#include <linux/sched.h>
#include <linux/spinlock.h>
#include <linux/list.h>
#include <linux/bug.h>
#include "kernel_bridge.h"
#include "internal.h"

static LIST_HEAD(pending_timers);
static DEFINE_SPINLOCK(timer_lock);
static struct task_struct *event_task;

void timer_setup(struct timer_list *timer, void (*callback)(struct timer_list *timer), unsigned int flags)
{
    INIT_LIST_HEAD(&timer->entry);
    timer->function = callback;
    timer->flags = flags;
    timer->expires = 0;
}

int mod_timer(struct timer_list *timer, unsigned long expires)
{
    unsigned long flags;
    spin_lock_irqsave(&timer_lock, flags);
    int was_pending = timer_pending(timer);
    timer->expires = expires;
    if (!was_pending)
        list_add_tail(&timer->entry, &pending_timers);
    spin_unlock_irqrestore(&timer_lock, flags);
    linux_compatibility_event_thread_wake();
    return was_pending;
}

void add_timer(struct timer_list *timer)
{
    mod_timer(timer, timer->expires);
}

int timer_delete(struct timer_list *timer)
{
    unsigned long flags;
    spin_lock_irqsave(&timer_lock, flags);
    int was_pending = timer_pending(timer);
    if (was_pending)
        list_del_init(&timer->entry);
    spin_unlock_irqrestore(&timer_lock, flags);
    return was_pending;
}

static struct timer_list *timer_take_expired(void)
{
    struct timer_list *timer;
    unsigned long flags;
    spin_lock_irqsave(&timer_lock, flags);
    list_for_each_entry(timer, &pending_timers, entry) {
        if (time_after_eq(jiffies, timer->expires)) {
            list_del_init(&timer->entry);
            spin_unlock_irqrestore(&timer_lock, flags);
            return timer;
        }
    }
    spin_unlock_irqrestore(&timer_lock, flags);
    return NULL;
}

/* Interrupts are polled once per tick until H1 delivers device interrupts (see docs/drivers/linux-driver-compatibility.md). */
static void event_thread_main(void *argument)
{
    (void)argument;
    for (;;) {
        struct timer_list *timer;
        while ((timer = timer_take_expired()))
            timer->function(timer);
        linux_compatibility_interrupts_poll();
        set_current_state(TASK_UNINTERRUPTIBLE);
        if (list_empty(&pending_timers) && !linux_compatibility_interrupts_registered()) {
            schedule();
            continue;
        }
        __set_current_state(TASK_RUNNING);
        unsigned long tick = jiffies;
        while (jiffies == tick)
            linux_compatibility_thread_yield();
    }
}

void linux_compatibility_event_thread_start(void)
{
    event_task = linux_compatibility_task_start(event_thread_main, NULL, "linux-events");
    BUG_ON(!event_task);
}

void linux_compatibility_event_thread_wake(void)
{
    if (event_task)
        wake_up_process(event_task);
}

struct sleeping_task {
    struct timer_list timer;
    struct task_struct *task;
};

static void sleeping_task_wake(struct timer_list *timer)
{
    struct sleeping_task *sleeper = from_timer(sleeper, timer, timer);
    wake_up_process(sleeper->task);
}

long schedule_timeout(long timeout)
{
    if (timeout == MAX_SCHEDULE_TIMEOUT) {
        schedule();
        return timeout;
    }
    struct sleeping_task sleeper = { .task = current };
    unsigned long expires = jiffies + timeout;
    timer_setup(&sleeper.timer, sleeping_task_wake, 0);
    mod_timer(&sleeper.timer, expires);
    schedule();
    timer_delete(&sleeper.timer);
    long remaining = (long)(expires - jiffies);
    return remaining < 0 ? 0 : remaining;
}

void msleep(unsigned int milliseconds)
{
    long timeout = (long)msecs_to_jiffies(milliseconds) + 1;
    while (timeout)
        timeout = schedule_timeout_uninterruptible(timeout);
}

void usleep_range(unsigned long minimum_microseconds, unsigned long maximum_microseconds)
{
    (void)maximum_microseconds;
    long timeout = (long)usecs_to_jiffies(minimum_microseconds);
    while (timeout)
        timeout = schedule_timeout_uninterruptible(timeout);
}

void udelay(unsigned long microseconds)
{
    linux_compatibility_delay_microseconds(microseconds);
}
