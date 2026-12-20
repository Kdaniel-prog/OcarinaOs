/* kernel/driver_compatibility/linux/device/interrupt.c — request_irq on real PCI interrupts, one thread per interrupt line; tasklets. */
#include <linux/interrupt.h>
#include <linux/irq_work.h>
#include <linux/list.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/errno.h>
#include <linux/sched.h>
#include <linux/wait.h>
#include <linux/delay.h>
#include <linux/completion.h>
#include "driver_compatibility/linux/kernel_bridge.h"
#include "driver_compatibility/linux/internal.h"

struct interrupt_action {
    unsigned int     irq;
    irq_handler_t    handler;
    irq_handler_t    thread_function;
    const char      *name;
    void            *dev_id;
    unsigned int     disable_depth;
    bool             removed;          /* free_irq: never called again, unlinked once the running pass ends */
    struct list_head entry;
};

/* One line per interrupt number, with its own thread so a sleeping handler stalls nothing else. */
struct interrupt_line {
    unsigned int        irq;
    bool                pending;       /* set from interrupt context */
    bool                in_progress;   /* the thread is running this line's handlers */
    unsigned long       completed_passes;
    bool                stopping;
    bool                attached;      /* a PCI interrupt signals this line */
    linux_compatibility_interrupt_source_t source;
    struct task_struct *thread;
    struct list_head    entry;
};

static LIST_HEAD(interrupt_actions);
static LIST_HEAD(interrupt_lines);
/* Woken whenever a line's handlers finish, so synchronize_irq can re-check. */
static DECLARE_WAIT_QUEUE_HEAD(interrupt_handlers_finished);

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
    wake_up_process(line->thread);
}

static bool interrupt_line_in_use(unsigned int irq)
{
    struct interrupt_action *action;
    list_for_each_entry(action, &interrupt_actions, entry)
        if (action->irq == irq)
            return true;
    return false;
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

static void interrupt_handlers_run(unsigned int irq)
{
    struct interrupt_action *action;
    list_for_each_entry(action, &interrupt_actions, entry) {
        if (action->irq != irq || action->removed)
            continue;
        irqreturn_t result = action->handler ? action->handler(irq, action->dev_id) : IRQ_WAKE_THREAD;
        if (result == IRQ_WAKE_THREAD && action->thread_function)
            action->thread_function(irq, action->dev_id);
    }
}

/* A handler may sleep; free_irq only unlinks an action between passes, so the walk stays valid. */
static void interrupt_thread_main(void *argument)
{
    struct interrupt_line *line = argument;
    for (;;) {
        linux_compatibility_set_current_state(TASK_INTERRUPTIBLE);
        if (READ_ONCE(line->stopping))
            break;
        if (!interrupt_line_runnable(line)) {
            schedule();
            continue;
        }
        __set_current_state(TASK_RUNNING);
        WRITE_ONCE(line->pending, false);
        line->in_progress = true;
        interrupt_handlers_run(line->irq);
        line->in_progress = false;
        line->completed_passes++;
        wake_up_all(&interrupt_handlers_finished);
        if (line->attached)
            linux_compatibility_pci_interrupt_unmask(&line->source);
    }
    __set_current_state(TASK_RUNNING);
    kfree(line);
}

static struct interrupt_line *interrupt_line_create(unsigned int irq)
{
    struct interrupt_line *line = kzalloc(sizeof(*line), GFP_KERNEL);
    if (!line)
        return NULL;
    line->irq = irq;
    line->thread = linux_compatibility_task_start(interrupt_thread_main, line, "irq");
    if (!line->thread) {
        kfree(line);
        return NULL;
    }
    list_add_tail(&line->entry, &interrupt_lines);
    return line;
}

/* The line's thread frees it; nothing signals the line any more once its PCI interrupt is detached. */
static void interrupt_line_stop(struct interrupt_line *line)
{
    list_del(&line->entry);
    WRITE_ONCE(line->stopping, true);
    wake_up_process(line->thread);
}

/* source is NULL for a line no device signals (the self-test's). */
static int interrupt_action_add(struct interrupt_action *action, const linux_compatibility_interrupt_source_t *source)
{
    struct interrupt_line *line = interrupt_line_find(action->irq);
    if (!line) {
        line = interrupt_line_create(action->irq);
        if (!line)
            return -ENOMEM;
        if (source) {
            line->source = *source;
            if (!linux_compatibility_pci_interrupt_attach(source, interrupt_line_signal, line)) {
                interrupt_line_stop(line);
                return -ENODEV;
            }
        }
        line->attached = source != NULL;
    }
    list_add_tail(&action->entry, &interrupt_actions);
    return 0;
}

int request_threaded_irq(unsigned int irq, irq_handler_t handler, irq_handler_t thread_function,
                         unsigned long flags, const char *name, void *dev_id)
{
    (void)flags;
    linux_compatibility_interrupt_source_t source;
    if (!linux_compatibility_pci_interrupt_source(irq, &source) || (!handler && !thread_function))
        return -EINVAL;
    struct interrupt_action *action = kzalloc(sizeof(*action), GFP_KERNEL);
    if (!action)
        return -ENOMEM;
    action->irq = irq;
    action->handler = handler;
    action->thread_function = thread_function;
    action->name = name;
    action->dev_id = dev_id;
    int error = interrupt_action_add(action, &source);
    if (error)
        kfree(action);
    return error;
}

static struct interrupt_action *interrupt_action_find(unsigned int irq, void *dev_id)
{
    struct interrupt_action *action;
    list_for_each_entry(action, &interrupt_actions, entry)
        if (action->irq == irq && action->dev_id == dev_id && !action->removed)
            return action;
    return NULL;
}

/* As Linux's __free_irq: the handler is not running when this returns, and never runs again. */
const void *free_irq(unsigned int irq, void *dev_id)
{
    struct interrupt_action *action = interrupt_action_find(irq, dev_id);
    if (!action)
        return NULL;
    action->removed = true;
    synchronize_irq(irq);
    const char *name = action->name;
    list_del(&action->entry);
    kfree(action);
    struct interrupt_line *line = interrupt_line_find(irq);
    if (line && !interrupt_line_in_use(irq)) {
        if (line->attached)
            linux_compatibility_pci_interrupt_detach(&line->source);
        interrupt_line_stop(line);
    }
    return name;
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
    struct interrupt_line *line = interrupt_line_find(irq);
    if (line)
        wake_up_process(line->thread);
}

static bool interrupt_pass_finished(unsigned int irq, unsigned long target)
{
    struct interrupt_line *line = interrupt_line_find(irq);
    return !line || !line->in_progress || line->completed_passes >= target;
}

/* Waits for the handler pass running now (handlers may sleep); later passes do not delay it, even in a storm. */
void synchronize_irq(unsigned int irq)
{
    struct interrupt_line *line = interrupt_line_find(irq);
    if (!line || !line->in_progress)
        return;
    unsigned long target = line->completed_passes + 1;
    wait_event(interrupt_handlers_finished, interrupt_pass_finished(irq, target));
}

/* ── Boot self-test: free_irq while a storm keeps signalling the line and the handler sleeps ── */

#define SELF_TEST_IRQ          0xFFFF0000u   /* no PCI device has it, so the line is never attached */
#define SELF_TEST_SETTLE_MS    100
#define SELF_TEST_HANDLER_MS   20     /* the threaded handler sleeps this long, so free_irq lands inside it */
#define SELF_TEST_STORM_LIMIT_MS 2000 /* the storm stops by itself if the test never stops it */

struct interrupt_storm {
    struct interrupt_line *line;
    bool                   stop;
    bool                   sleeper_running;
    unsigned int           sleeper_runs;
    unsigned int           other_runs;
    struct completion      finished;
};

static struct interrupt_storm storm;

static irqreturn_t storm_sleeping_handler(int irq, void *dev_id)
{
    (void)irq;
    (void)dev_id;
    storm.sleeper_running = true;
    msleep(SELF_TEST_HANDLER_MS);
    storm.sleeper_runs++;
    storm.sleeper_running = false;
    return IRQ_HANDLED;
}

static irqreturn_t storm_other_handler(int irq, void *dev_id)
{
    (void)irq;
    (void)dev_id;
    storm.other_runs++;
    return IRQ_HANDLED;
}

static void storm_main(void *argument)
{
    (void)argument;
    unsigned long deadline = jiffies + msecs_to_jiffies(SELF_TEST_STORM_LIMIT_MS);
    while (!READ_ONCE(storm.stop) && time_before(jiffies, deadline)) {
        interrupt_line_signal(storm.line);
        msleep(1);
    }
    complete(&storm.finished);
}

static struct interrupt_action *storm_action(irq_handler_t handler, irq_handler_t thread_function, void *dev_id)
{
    struct interrupt_action *action = kzalloc(sizeof(*action), GFP_KERNEL);
    if (!action)
        return NULL;
    *action = (struct interrupt_action){ .irq = SELF_TEST_IRQ, .handler = handler, .thread_function = thread_function,
                                         .name = "self-test", .dev_id = dev_id };
    if (interrupt_action_add(action, NULL) == 0)
        return action;
    kfree(action);
    return NULL;
}

/* After free_irq returns, the sleeping handler is not running and never runs again; the shared line keeps working. */
static bool storm_free_irq_checks(void *sleeper_cookie)
{
    msleep(SELF_TEST_SETTLE_MS);
    for (int attempt = 0; attempt < SELF_TEST_SETTLE_MS && !storm.sleeper_running; attempt++)
        msleep(1);
    bool freed_while_running = storm.sleeper_running;
    free_irq(SELF_TEST_IRQ, sleeper_cookie);
    bool idle_at_return = !storm.sleeper_running;
    unsigned int sleeper_runs = storm.sleeper_runs, other_runs = storm.other_runs;
    msleep(SELF_TEST_SETTLE_MS);
    return freed_while_running && idle_at_return && storm.sleeper_runs == sleeper_runs && storm.other_runs > other_runs;
}

bool linux_compatibility_interrupt_self_test(void)
{
    static int sleeper_cookie, other_cookie;
    memset(&storm, 0, sizeof(storm));
    init_completion(&storm.finished);
    if (!storm_action(NULL, storm_sleeping_handler, &sleeper_cookie))
        return false;
    bool passed = storm_action(storm_other_handler, NULL, &other_cookie) != NULL;
    storm.line = interrupt_line_find(SELF_TEST_IRQ);
    if (passed && linux_compatibility_task_start(storm_main, NULL, "irq-storm")) {
        passed = storm_free_irq_checks(&sleeper_cookie);
        WRITE_ONCE(storm.stop, true);
        wait_for_completion(&storm.finished);
    } else {
        passed = false;
    }
    free_irq(SELF_TEST_IRQ, &sleeper_cookie);
    free_irq(SELF_TEST_IRQ, &other_cookie);
    return passed && !interrupt_line_find(SELF_TEST_IRQ);
}

static struct tasklet_struct *pending_tasklets;

void tasklet_setup(struct tasklet_struct *tasklet, void (*callback)(struct tasklet_struct *tasklet))
{
    memset(tasklet, 0, sizeof(*tasklet));
    tasklet->callback = callback;
    tasklet->use_callback = true;
}

void tasklet_init(struct tasklet_struct *tasklet, void (*function)(unsigned long data), unsigned long data)
{
    memset(tasklet, 0, sizeof(*tasklet));
    tasklet->func = function;
    tasklet->data = data;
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

/* Fence arrays and chains defer signalling to avoid recursion under the producer's spinlock. */
static LLIST_HEAD(pending_interrupt_work);

bool irq_work_queue(struct irq_work *work)
{
    unsigned int flags = atomic_fetch_or(IRQ_WORK_PENDING | IRQ_WORK_BUSY, &work->node.a_flags);
    if (flags & IRQ_WORK_PENDING)
        return false;
    llist_add(&work->node.llist, &pending_interrupt_work);
    linux_compatibility_event_thread_wake();
    return true;
}

static void interrupt_work_run(void)
{
    struct llist_node *node = llist_del_all(&pending_interrupt_work);
    while (node) {
        struct irq_work *work = llist_entry(node, struct irq_work, node.llist);
        node = node->next;
        /* The callback may drop the last reference. RCU keeps the fence alive through the flag update. */
        rcu_read_lock();
        int flags = atomic_fetch_andnot(IRQ_WORK_PENDING, &work->node.a_flags) & ~IRQ_WORK_PENDING;
        work->func(work);
        atomic_cmpxchg(&work->node.a_flags, flags, flags & ~IRQ_WORK_BUSY);
        rcu_read_unlock();
    }
}

bool linux_compatibility_tasklets_pending(void)
{
    return pending_tasklets != NULL || !llist_empty(&pending_interrupt_work);
}

void linux_compatibility_tasklets_run(void)
{
    interrupt_work_run();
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
