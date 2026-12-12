/* linux/timer.h — timer_list callbacks, run by the shim event thread. */
#pragma once
#include <linux/types.h>
#include <linux/list.h>
#include <linux/jiffies.h>
#include <linux/container_of.h>

struct timer_list {
    struct list_head entry;
    unsigned long    expires;
    void           (*function)(struct timer_list *timer);
    u32              flags;
};

#define TIMER_DEFERRABLE 0x00080000
#define TIMER_PINNED     0x00100000
#define TIMER_IRQSAFE    0x00200000

#define __TIMER_INITIALIZER(name, callback, timer_flags) { .entry = LIST_HEAD_INIT((name).entry), \
    .function = (callback), .flags = (timer_flags) }
#define DEFINE_TIMER(name, callback) struct timer_list name = __TIMER_INITIALIZER(name, callback, 0)
#define from_timer(variable, callback_timer, timer_field) \
    container_of(callback_timer, typeof(*variable), timer_field)

void timer_setup(struct timer_list *timer, void (*callback)(struct timer_list *timer), unsigned int flags);
void add_timer(struct timer_list *timer);
int  mod_timer(struct timer_list *timer, unsigned long expires);
int  timer_delete(struct timer_list *timer);

static inline int timer_pending(const struct timer_list *timer)
{
    return !list_empty(&timer->entry);
}

#define timer_setup_on_stack(timer, callback, flags) timer_setup(timer, callback, flags)
#define destroy_timer_on_stack(timer)  do { (void)(timer); } while (0)
#define timer_delete_sync(timer)       timer_delete(timer)
#define timer_shutdown_sync(timer)     timer_delete(timer)
#define del_timer(timer)               timer_delete(timer)
#define del_timer_sync(timer)          timer_delete(timer)
#define add_timer_on(timer, cpu)       add_timer(timer)
#define mod_timer_pending(timer, expires) (timer_pending(timer) ? mod_timer(timer, expires) : 0)
