/* kernel/linux_compatibility/interrupt.c — request_irq on real PCI interrupts, run on the event thread; tasklets. */
#include <linux/interrupt.h>
#include <linux/list.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/errno.h>
#include "kernel_bridge.h"
#include "internal.h"

struct interrupt_action {
    unsigned int     irq;
    irq_handler_t    handler;
    irq_handler_t    thread_function;
    const char      *name;
    void            *dev_id;
    unsigned int     disable_depth;
    struct list_head entry;
};

/* One line per delegated PCI device; the bridge signals it from interrupt context. */
struct interrupt_line {
    unsigned int     irq;
    bool             pending;
    struct list_head entry;
};

static LIST_HEAD(interrupt_actions);
static LIST_HEAD(interrupt_lines);

static struct interrupt_line *interrupt_line_find(unsigned int irq)
{
    struct interrupt_line *line;
    list_for_each_entry(line, &interrupt_lines, entry)
        if (line->irq == irq)
            return line;
    return NULL;
}

static void interrupt_line_signal(void *context)
{
    struct interrupt_line *line = context;
    WRITE_ONCE(line->pending, true);
    linux_compatibility_event_thread_wake();
}

static bool interrupt_line_in_use(unsigned int irq)
{
    struct interrupt_action *action;
    list_for_each_entry(action, &interrupt_actions, entry)
        if (action->irq == irq)
            return true;
    return false;
}

int request_threaded_irq(unsigned int irq, irq_handler_t handler, irq_handler_t thread_function,
                         unsigned long flags, const char *name, void *dev_id)
{
    (void)flags;
    int index = linux_compatibility_pci_index_of_irq(irq);
    if (index < 0 || (!handler && !thread_function))
        return -EINVAL;
    struct interrupt_action *action = kzalloc(sizeof(*action), GFP_KERNEL);
    if (!action)
        return -ENOMEM;
    action->irq = irq;
    action->handler = handler;
    action->thread_function = thread_function;
    action->name = name;
    action->dev_id = dev_id;
    if (!interrupt_line_find(irq)) {
        struct interrupt_line *line = kzalloc(sizeof(*line), GFP_KERNEL);
        if (!line) {
            kfree(action);
            return -ENOMEM;
        }
        line->irq = irq;
        list_add_tail(&line->entry, &interrupt_lines);
        if (!linux_compatibility_pci_interrupt_attach(index, interrupt_line_signal, line)) {
            list_del(&line->entry);
            kfree(line);
            kfree(action);
            return -ENODEV;
        }
    }
    list_add_tail(&action->entry, &interrupt_actions);
    return 0;
}

const void *free_irq(unsigned int irq, void *dev_id)
{
    struct interrupt_action *action;
    list_for_each_entry(action, &interrupt_actions, entry) {
        if (action->irq == irq && action->dev_id == dev_id) {
            const char *name = action->name;
            list_del(&action->entry);
            kfree(action);
            struct interrupt_line *line = interrupt_line_find(irq);
            if (line && !interrupt_line_in_use(irq)) {
                linux_compatibility_pci_interrupt_detach(linux_compatibility_pci_index_of_irq(irq));
                list_del(&line->entry);
                kfree(line);
            }
            return name;
        }
    }
    return NULL;
}

static void interrupt_actions_adjust(unsigned int irq, int change)
{
    struct interrupt_action *action;
    list_for_each_entry(action, &interrupt_actions, entry)
        if (action->irq == irq)
            action->disable_depth += change;
}

void disable_irq_nosync(unsigned int irq)
{
    interrupt_actions_adjust(irq, 1);
}

void disable_irq(unsigned int irq)
{
    disable_irq_nosync(irq);
    synchronize_irq(irq);
}

void enable_irq(unsigned int irq)
{
    interrupt_actions_adjust(irq, -1);
    linux_compatibility_event_thread_wake();
}

/* Handlers only run on the event thread under the kernel lock, so none is mid-flight while another thread runs. */
void synchronize_irq(unsigned int irq)
{
    (void)irq;
}

static bool interrupt_line_runnable(const struct interrupt_line *line)
{
    struct interrupt_action *action;
    if (!READ_ONCE(line->pending))
        return false;
    list_for_each_entry(action, &interrupt_actions, entry)
        if (action->irq == line->irq && action->disable_depth)
            return false;
    return true;
}

bool linux_compatibility_interrupts_pending(void)
{
    struct interrupt_line *line;
    list_for_each_entry(line, &interrupt_lines, entry)
        if (interrupt_line_runnable(line))
            return true;
    return false;
}

void linux_compatibility_interrupts_run(void)
{
    struct interrupt_line *line, *next_line;
    list_for_each_entry_safe(line, next_line, &interrupt_lines, entry) {
        if (!interrupt_line_runnable(line))
            continue;
        WRITE_ONCE(line->pending, false);
        unsigned int irq = line->irq;
        struct interrupt_action *action, *next_action;
        list_for_each_entry_safe(action, next_action, &interrupt_actions, entry) {
            if (action->irq != irq)
                continue;
            irqreturn_t result = action->handler ? action->handler(irq, action->dev_id) : IRQ_WAKE_THREAD;
            if (result == IRQ_WAKE_THREAD && action->thread_function)
                action->thread_function(irq, action->dev_id);
        }
        if (interrupt_line_find(irq))
            linux_compatibility_pci_interrupt_unmask(linux_compatibility_pci_index_of_irq(irq));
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
