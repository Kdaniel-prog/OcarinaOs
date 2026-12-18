/* kernel/driver_compatibility/linux/runtime/rcu.c — RCU: grace periods end once the kernel lock changes hands (see docs/drivers/linux-driver-compatibility.md, "RCU"). */
#include <linux/rcupdate.h>
#include <linux/list.h>
#include <linux/slab.h>
#include "driver_compatibility/linux/internal.h"

#define KVFREE_OFFSET_LIMIT 4096   /* kernel/rcu/rcu.h: no function lives in the first page */

static struct rcu_head *pending_callbacks;
static struct rcu_head **pending_tail = &pending_callbacks;

/* Readers never sleep and only the kernel lock owner runs Linux code, so callbacks run safely on the event thread. */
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
