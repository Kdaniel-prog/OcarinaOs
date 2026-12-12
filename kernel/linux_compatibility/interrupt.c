/* kernel/linux_compatibility/interrupt.c — request_irq; handlers are polled by the event thread until H1 interrupt routing exists. */
#include <linux/interrupt.h>
#include <linux/list.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/errno.h>
#include "internal.h"

struct interrupt_action {
    unsigned int     irq;
    irq_handler_t    handler;
    irq_handler_t    thread_function;
    unsigned long    flags;
    const char      *name;
    void            *dev_id;
    unsigned int     disable_depth;
    struct list_head entry;
};

static LIST_HEAD(interrupt_actions);
static DEFINE_SPINLOCK(interrupt_lock);

int request_threaded_irq(unsigned int irq, irq_handler_t handler, irq_handler_t thread_function,
                         unsigned long flags, const char *name, void *dev_id)
{
    if (!irq || (!handler && !thread_function))
        return -EINVAL;
    struct interrupt_action *action = kzalloc(sizeof(*action), GFP_KERNEL);
    if (!action)
        return -ENOMEM;
    action->irq = irq;
    action->handler = handler;
    action->thread_function = thread_function;
    action->flags = flags;
    action->name = name;
    action->dev_id = dev_id;
    unsigned long irq_flags;
    spin_lock_irqsave(&interrupt_lock, irq_flags);
    list_add_tail(&action->entry, &interrupt_actions);
    spin_unlock_irqrestore(&interrupt_lock, irq_flags);
    linux_compatibility_event_thread_wake();
    return 0;
}

const void *free_irq(unsigned int irq, void *dev_id)
{
    struct interrupt_action *action;
    unsigned long flags;
    spin_lock_irqsave(&interrupt_lock, flags);
    list_for_each_entry(action, &interrupt_actions, entry) {
        if (action->irq == irq && action->dev_id == dev_id) {
            const char *name = action->name;
            list_del(&action->entry);
            spin_unlock_irqrestore(&interrupt_lock, flags);
            kfree(action);
            return name;
        }
    }
    spin_unlock_irqrestore(&interrupt_lock, flags);
    return NULL;
}

static void interrupt_line_adjust(unsigned int irq, int change)
{
    struct interrupt_action *action;
    unsigned long flags;
    spin_lock_irqsave(&interrupt_lock, flags);
    list_for_each_entry(action, &interrupt_actions, entry)
        if (action->irq == irq)
            action->disable_depth += change;
    spin_unlock_irqrestore(&interrupt_lock, flags);
}

void disable_irq_nosync(unsigned int irq)
{
    interrupt_line_adjust(irq, 1);
}

void disable_irq(unsigned int irq)
{
    disable_irq_nosync(irq);
    synchronize_irq(irq);
}

void enable_irq(unsigned int irq)
{
    interrupt_line_adjust(irq, -1);
}

/* Handlers only run on the cooperative event thread, so none is mid-flight while another thread runs. */
void synchronize_irq(unsigned int irq)
{
    (void)irq;
}

bool linux_compatibility_interrupts_registered(void)
{
    return !list_empty(&interrupt_actions);
}

void linux_compatibility_interrupts_poll(void)
{
    struct interrupt_action *action;
    list_for_each_entry(action, &interrupt_actions, entry) {
        if (action->disable_depth)
            continue;
        irqreturn_t result = action->handler ? action->handler(action->irq, action->dev_id) : IRQ_WAKE_THREAD;
        if (result == IRQ_WAKE_THREAD && action->thread_function)
            action->thread_function(action->irq, action->dev_id);
    }
}

static struct tasklet_struct *pending_tasklets;

void tasklet_setup(struct tasklet_struct *tasklet, void (*callback)(struct tasklet_struct *tasklet))
{
    memset(tasklet, 0, sizeof(*tasklet));
    tasklet->callback = callback;
    tasklet->use_callback = true;
}

/* tasklet_schedule() set TASKLET_STATE_SCHED, so a tasklet is queued at most once. */
void __tasklet_schedule(struct tasklet_struct *tasklet)
{
    tasklet->next = pending_tasklets;
    pending_tasklets = tasklet;
    linux_compatibility_event_thread_wake();
}

void tasklet_kill(struct tasklet_struct *tasklet)
{
    for (struct tasklet_struct **link = &pending_tasklets; *link; link = &(*link)->next) {
        if (*link == tasklet) {
            *link = tasklet->next;
            break;
        }
    }
    clear_bit(TASKLET_STATE_SCHED, &tasklet->state);
}

bool linux_compatibility_tasklets_pending(void)
{
    return pending_tasklets != NULL;
}

void linux_compatibility_tasklets_run(void)
{
    while (pending_tasklets) {
        struct tasklet_struct *tasklet = pending_tasklets;
        pending_tasklets = tasklet->next;
        clear_bit(TASKLET_STATE_SCHED, &tasklet->state);
        if (atomic_read(&tasklet->count))
            continue;   /* disabled: dropped, like a tasklet killed while disabled */
        if (tasklet->use_callback)
            tasklet->callback(tasklet);
        else
            tasklet->func(tasklet->data);
    }
}
