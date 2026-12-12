/* kernel/linux_compatibility/timer.c — timer_list, delays and the event thread that runs timers and polled interrupts. */
#include <linux/timer.h>
#include <linux/delay.h>
#include <linux/sched.h>
#include <linux/list.h>
#include <linux/bug.h>
#include "kernel_bridge.h"
#include "internal.h"

#define UDELAY_MULTIPLIER 0x10c7   /* asm-generic/delay.h: 2**32 / 1000000, rounded up */

static HLIST_HEAD(pending_timers);
static struct task_struct *event_task;

void timer_init_key(struct timer_list *timer, void (*callback)(struct timer_list *timer), unsigned int flags,
                    const char *name, struct lock_class_key *key)
{
    (void)name;
    (void)key;
    timer->entry.pprev = NULL;
    timer->function = callback;
    timer->flags = flags;
    timer->expires = 0;
}

int mod_timer(struct timer_list *timer, unsigned long expires)
{
    int was_pending = timer_pending(timer);
    timer->expires = expires;
    if (!was_pending)
        hlist_add_head(&timer->entry, &pending_timers);
    linux_compatibility_event_thread_wake();
    return was_pending;
}

int mod_timer_pending(struct timer_list *timer, unsigned long expires)
{
    return timer_pending(timer) ? mod_timer(timer, expires) : 0;
}

void add_timer(struct timer_list *timer)
{
    mod_timer(timer, timer->expires);
}

int timer_delete(struct timer_list *timer)
{
    int was_pending = timer_pending(timer);
    if (was_pending)
        hlist_del_init(&timer->entry);
    return was_pending;
}

/* Callbacks run on the event thread under the kernel lock, so none is mid-flight while the caller runs. */
int timer_delete_sync(struct timer_list *timer)
{
    return timer_delete(timer);
}

int timer_shutdown_sync(struct timer_list *timer)
{
    int was_pending = timer_delete(timer);
    timer->function = NULL;
    return was_pending;
}

static struct timer_list *timer_take_expired(void)
{
    struct timer_list *timer;
    hlist_for_each_entry(timer, &pending_timers, entry) {
        if (time_after_eq(jiffies, timer->expires)) {
            hlist_del_init(&timer->entry);
            return timer;
        }
    }
    return NULL;
}

/* Tick at which the event thread must run next: the earliest timer, or the next tick while interrupts are polled. */
static unsigned long next_event_tick(void)
{
    struct timer_list *timer;
    unsigned long next = 0;
    hlist_for_each_entry(timer, &pending_timers, entry)
        if (!next || time_before(timer->expires, next))
            next = timer->expires;
    unsigned long hrtimer_tick = linux_compatibility_hrtimers_next_tick();
    if (hrtimer_tick && (!next || time_before(hrtimer_tick, next)))
        next = hrtimer_tick;
    if (linux_compatibility_interrupts_registered() && (!next || time_after(next, jiffies + 1)))
        next = jiffies + 1;
    return next;
}

/* Interrupts are polled once per tick until H1 routes device interrupts (see docs/drivers/linux-driver-compatibility.md). */
static void event_thread_main(void *argument)
{
    (void)argument;
    for (;;) {
        struct timer_list *timer;
        while ((timer = timer_take_expired()))
            if (timer->function)
                timer->function(timer);
        linux_compatibility_hrtimers_run();
        linux_compatibility_tasklets_run();
        linux_compatibility_rcu_callbacks_run();
        linux_compatibility_interrupts_poll();
        __set_current_state(TASK_INTERRUPTIBLE);
        if (linux_compatibility_rcu_callbacks_pending() || linux_compatibility_tasklets_pending()) {
            __set_current_state(TASK_RUNNING);
            continue;
        }
        unsigned long next = next_event_tick();
        if (!next)
            schedule();
        else if (time_after(next, jiffies))
            schedule_timeout((long)(next - jiffies));
        __set_current_state(TASK_RUNNING);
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

unsigned long __msecs_to_jiffies(const unsigned int milliseconds)
{
    if ((int)milliseconds < 0)
        return MAX_JIFFY_OFFSET;
    return DIV_ROUND_UP((unsigned long)milliseconds, MSEC_PER_SEC / HZ);
}

unsigned long __usecs_to_jiffies(const unsigned int microseconds)
{
    return DIV_ROUND_UP((unsigned long)microseconds, USEC_PER_SEC / HZ);
}

void __udelay(unsigned long microseconds)
{
    linux_compatibility_delay_microseconds(microseconds);
}

void __const_udelay(unsigned long scaled_microseconds)
{
    linux_compatibility_delay_microseconds(DIV_ROUND_UP(scaled_microseconds, UDELAY_MULTIPLIER));
}

void __ndelay(unsigned long nanoseconds)
{
    linux_compatibility_delay_microseconds(DIV_ROUND_UP(nanoseconds, NSEC_PER_USEC));
}
