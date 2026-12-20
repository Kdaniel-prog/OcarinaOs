/* kernel/driver_compatibility/linux/runtime/timer.c — timer_list in an expiry-ordered tree, delays, and the event thread that runs timers, hrtimers, tasklets, NAPI polls and RCU callbacks. */
#include <linux/bottom_half.h>
#include <linux/timer.h>
#include <linux/delay.h>
#include <linux/sched.h>
#include <linux/list.h>
#include <linux/slab.h>
#include <linux/timerqueue.h>
#include <linux/timekeeping.h>
#include <linux/bug.h>
#include "driver_compatibility/linux/kernel_bridge.h"
#include "driver_compatibility/linux/internal.h"

#define UDELAY_MULTIPLIER 0x10c7   /* asm-generic/delay.h: 2**32 / 1000000, rounded up */

/* A pending timer_list owns one node in a tree ordered by expiry; entry.next points to it, entry.pprev marks "pending". */
struct timer_node {
    struct timerqueue_node node;
    struct timer_list     *timer;
};

static struct timerqueue_head pending_timers = { .rb_root = RB_ROOT_CACHED };
static struct task_struct *event_task;

static struct timer_node *timer_node_of(const struct timer_list *timer)
{
    return (struct timer_node *)timer->entry.next;
}

static void timer_unlink(struct timer_list *timer)
{
    struct timer_node *node = timer_node_of(timer);
    timerqueue_del(&pending_timers, &node->node);
    kfree(node);
    timer->entry.next = NULL;
    timer->entry.pprev = NULL;
}

void timer_init_key(struct timer_list *timer, void (*callback)(struct timer_list *timer), unsigned int flags,
                    const char *name, struct lock_class_key *key)
{
    (void)name;
    (void)key;
    timer->entry.next = NULL;
    timer->entry.pprev = NULL;
    timer->function = callback;
    timer->flags = flags;
    timer->expires = 0;
}

/* The tree key: Linux compares jiffies by signed difference, so jiffies + MAX_SCHEDULE_TIMEOUT (L2CAP) must sort last, not first. */
static ktime_t timer_key(unsigned long expires)
{
    long remaining = (long)(expires - jiffies);
    return (ktime_t)(jiffies + clamp(remaining, 0L, LONG_MAX / 2));
}

int mod_timer(struct timer_list *timer, unsigned long expires)
{
    int was_pending = timer_pending(timer);
    struct timer_node *node = was_pending ? timer_node_of(timer) : kmalloc(sizeof(*node), GFP_ATOMIC);
    if (!node) {
        WARN_ONCE(1, "timer %ps dropped: out of memory\n", timer->function);
        return 0;
    }
    if (was_pending)
        timerqueue_del(&pending_timers, &node->node);
    else
        timerqueue_init(&node->node);
    timer->expires = expires;
    node->timer = timer;
    node->node.expires = timer_key(expires);
    timerqueue_add(&pending_timers, &node->node);
    timer->entry.next = (struct hlist_node *)node;
    timer->entry.pprev = &timer->entry.next;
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
        timer_unlink(timer);
    return was_pending;
}

/* Callbacks run on the event thread under the Linux lock and never sleep, so none is mid-flight while the caller runs. */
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
    struct timerqueue_node *earliest = timerqueue_getnext(&pending_timers);
    if (!earliest || time_before(jiffies, (unsigned long)earliest->expires))
        return NULL;
    struct timer_list *timer = container_of(earliest, struct timer_node, node)->timer;
    timer_unlink(timer);
    return timer;
}

/* Monotonic nanoseconds at which the event thread must run next: the earliest timer or hrtimer, 0 when none can fire. */
static u64 next_event_deadline(void)
{
    struct timerqueue_node *earliest = timerqueue_getnext(&pending_timers);
    u64 next = earliest && earliest->expires < KTIME_MAX / TICK_NSEC ? (u64)earliest->expires * TICK_NSEC : 0;
    u64 hrtimer_deadline = linux_compatibility_hrtimers_next_deadline();
    if (hrtimer_deadline && (!next || hrtimer_deadline < next))
        next = hrtimer_deadline;
    return next;
}

static void event_thread_main(void *argument)
{
    (void)argument;
    for (;;) {
        struct timer_list *timer;
        local_bh_disable();   // these callbacks run in softirq context under Linux
        while ((timer = timer_take_expired()))
            if (timer->function)
                timer->function(timer);
        linux_compatibility_hrtimers_run();
        linux_compatibility_tasklets_run();
        linux_compatibility_napi_run();
        linux_compatibility_rcu_callbacks_run();
        local_bh_enable();
        linux_compatibility_set_current_state(TASK_INTERRUPTIBLE);
        if (linux_compatibility_rcu_callbacks_pending() || linux_compatibility_tasklets_pending() ||
            linux_compatibility_napi_pending()) {
            __set_current_state(TASK_RUNNING);
            continue;
        }
        u64 next = next_event_deadline();
        if (!next)
            schedule();
        else if (next > (u64)ktime_get())
            linux_compatibility_schedule_until(next);
        __set_current_state(TASK_RUNNING);
    }
}

bool linux_compatibility_event_thread_start(void)
{
    event_task = linux_compatibility_task_start(event_thread_main, NULL, "linux-events");
    return event_task != NULL;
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
