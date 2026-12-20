/* kernel/driver_compatibility/linux/runtime/rcu.c — RCU: grace periods end once the Linux lock changes hands (see docs/drivers/linux-driver-compatibility.md, "RCU"). */
#include <linux/rcupdate.h>
#include <linux/list.h>
#include <linux/slab.h>
#include "driver_compatibility/linux/internal.h"
#include <linux/srcu.h>
#include <linux/mutex.h>
#include <linux/swait.h>

#define KVFREE_OFFSET_LIMIT 4096   /* kernel/rcu/rcu.h: no function lives in the first page */

static struct rcu_head *pending_callbacks;
static struct rcu_head **pending_tail = &pending_callbacks;

/* Readers never sleep and only the Linux lock owner runs Linux code, so callbacks run safely on the event thread. */
void call_rcu(struct rcu_head *head, rcu_callback_t function)
{
    head->func = function;
    head->next = NULL;
    *pending_tail = head;
    pending_tail = &head->next;
    linux_compatibility_event_thread_wake();
}

/* A caller outside a read-side section cannot overlap any reader: no other Linux code runs meanwhile. */
void synchronize_rcu(void)
{
}

/* As in kernel/rcu/tiny.c, a small "function" value is the offset of the rcu_head inside the object to free. */
void kvfree_call_rcu(struct rcu_head *head, void *pointer)
{
    if (!head) {
        kvfree(pointer);
        return;
    }
    call_rcu(head, (rcu_callback_t)((void *)head - pointer));
}

void rcu_barrier(void)
{
    linux_compatibility_rcu_callbacks_run();
}

bool linux_compatibility_rcu_callbacks_pending(void)
{
    return pending_callbacks != NULL;
}

void linux_compatibility_rcu_callbacks_run(void)
{
    struct rcu_head *head = pending_callbacks;
    pending_callbacks = NULL;
    pending_tail = &pending_callbacks;
    while (head) {
        struct rcu_head *next = head->next;
        if ((unsigned long)head->func < KVFREE_OFFSET_LIMIT)
            kvfree((void *)head - (unsigned long)head->func);
        else
            head->func(head);
        head = next;
    }
}

/* Sleepable RCU (CONFIG_TINY_SRCU layout): readers may sleep, so a grace period waits for the reader count of the old index. */
static DEFINE_MUTEX(srcu_grace_period_lock);

int init_srcu_struct(struct srcu_struct *srcu)
{
    *srcu = (struct srcu_struct){};
    init_swait_queue_head(&srcu->srcu_wq);
    return 0;
}

void cleanup_srcu_struct(struct srcu_struct *srcu)
{
    WARN_ON(srcu->srcu_lock_nesting[0] || srcu->srcu_lock_nesting[1]);
}

void __srcu_read_unlock(struct srcu_struct *srcu, int index)
{
    short nesting = READ_ONCE(srcu->srcu_lock_nesting[index]) - 1;
    struct swait_queue *waiter;
    WRITE_ONCE(srcu->srcu_lock_nesting[index], nesting);
    if (nesting || !READ_ONCE(srcu->srcu_gp_waiting))
        return;
    list_for_each_entry(waiter, &srcu->srcu_wq.task_list, task_list)
        wake_up_process(waiter->task);
}

/* Grace periods run one at a time, so the index new readers move to has no readers left from an earlier one. */
/* Grace periods end synchronously in synchronize_srcu, so the work DEFINE_SRCU sets up is never queued. */
void srcu_drive_gp(struct work_struct *work)
{
    (void)work;
}

void synchronize_srcu(struct srcu_struct *srcu)
{
    struct swait_queue waiter = { .task = current };
    mutex_lock(&srcu_grace_period_lock);
    int index = ((READ_ONCE(srcu->srcu_idx) + 1) & 0x2) >> 1;
    WRITE_ONCE(srcu->srcu_idx, srcu->srcu_idx + 2);
    WRITE_ONCE(srcu->srcu_gp_waiting, 1);
    while (READ_ONCE(srcu->srcu_lock_nesting[index])) {
        list_add(&waiter.task_list, &srcu->srcu_wq.task_list);
        linux_compatibility_set_current_state(TASK_UNINTERRUPTIBLE);
        if (READ_ONCE(srcu->srcu_lock_nesting[index]))
            schedule();
        __set_current_state(TASK_RUNNING);
        list_del(&waiter.task_list);
    }
    WRITE_ONCE(srcu->srcu_gp_waiting, 0);
    mutex_unlock(&srcu_grace_period_lock);
}
