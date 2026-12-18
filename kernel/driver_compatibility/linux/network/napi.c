/* kernel/driver_compatibility/linux/network/napi.c — NAPI: scheduled polls run on the linux-events thread, like the NET_RX softirq (state rules of net/core/dev.c). */
#include <linux/netdevice.h>
#include <linux/wait.h>
#include <linux/sched.h>
#include "driver_compatibility/linux/internal.h"

static LIST_HEAD(scheduled_polls);
static DECLARE_WAIT_QUEUE_HEAD(napi_idle);   /* woken when an instance gives up NAPI_STATE_SCHED */

void netif_napi_add_weight_locked(struct net_device *dev, struct napi_struct *napi,
                                  int (*poll)(struct napi_struct *, int), int weight)
{
    INIT_LIST_HEAD(&napi->poll_list);
    napi->poll = poll;
    napi->weight = weight;
    napi->dev = dev;
    napi->state = NAPIF_STATE_SCHED | NAPIF_STATE_NPSVC;   // added disabled, napi_enable starts it
    list_add_rcu(&napi->dev_list, &dev->napi_list);
    set_bit(NAPI_STATE_LISTED, &napi->state);
}

void __netif_napi_del_locked(struct napi_struct *napi)
{
    if (test_and_clear_bit(NAPI_STATE_LISTED, &napi->state))
        list_del_rcu(&napi->dev_list);
}

void napi_enable(struct napi_struct *napi)
{
    clear_bit(NAPI_STATE_NPSVC, &napi->state);
    smp_mb__before_atomic();
    clear_bit(NAPI_STATE_SCHED, &napi->state);
}

/* Takes NAPI_STATE_SCHED away from the poller: blocks until the running or scheduled poll completes. */
void napi_disable(struct napi_struct *napi)
{
    set_bit(NAPI_STATE_DISABLE, &napi->state);
    wait_event(napi_idle, !test_and_set_bit(NAPI_STATE_SCHED, &napi->state));
    set_bit(NAPI_STATE_NPSVC, &napi->state);
    clear_bit(NAPI_STATE_DISABLE, &napi->state);
}

bool napi_schedule_prep(struct napi_struct *napi)
{
    unsigned long value = READ_ONCE(napi->state), new_value;
    do {
        if (value & NAPIF_STATE_DISABLE)
            return false;
        new_value = value | NAPIF_STATE_SCHED;
        if (value & NAPIF_STATE_SCHED)
            new_value |= NAPIF_STATE_MISSED;   // poll once more after the running one completes
    } while (!try_cmpxchg(&napi->state, &value, new_value));
    return !(value & NAPIF_STATE_SCHED);
}

void __napi_schedule(struct napi_struct *napi)
{
    list_add_tail(&napi->poll_list, &scheduled_polls);
    linux_compatibility_event_thread_wake();
}

bool napi_complete_done(struct napi_struct *napi, int work_done)
{
    (void)work_done;
    if (napi->state & (NAPIF_STATE_NPSVC | NAPIF_STATE_IN_BUSY_POLL))
        return false;
    list_del_init(&napi->poll_list);
    unsigned long value = READ_ONCE(napi->state), new_value;
    do {
        WARN_ON_ONCE(!(value & NAPIF_STATE_SCHED));
        new_value = value & ~(NAPIF_STATE_MISSED | NAPIF_STATE_SCHED | NAPIF_STATE_SCHED_THREADED |
                              NAPIF_STATE_PREFER_BUSY_POLL);
        if (value & NAPIF_STATE_MISSED)
            new_value |= NAPIF_STATE_SCHED;
    } while (!try_cmpxchg(&napi->state, &value, new_value));
    if (value & NAPIF_STATE_MISSED) {
        __napi_schedule(napi);
        return false;
    }
    wake_up_all(&napi_idle);
    return true;
}

bool linux_compatibility_napi_pending(void)
{
    return !list_empty(&scheduled_polls);
}

/* One pass over the polls scheduled so far; an instance that used its whole budget goes to the back. */
void linux_compatibility_napi_run(void)
{
    LIST_HEAD(this_pass);
    list_splice_init(&scheduled_polls, &this_pass);
    while (!list_empty(&this_pass)) {
        struct napi_struct *napi = list_first_entry(&this_pass, struct napi_struct, poll_list);
        list_del_init(&napi->poll_list);
        int work = napi->poll(napi, napi->weight);
        if (work < napi->weight || !test_bit(NAPI_STATE_SCHED, &napi->state) || !list_empty(&napi->poll_list))
            continue;
        if (napi_disable_pending(napi))
            napi_complete(napi);
        else
            list_add_tail(&napi->poll_list, &scheduled_polls);
    }
}

static void dummy_netdev_setup(struct net_device *dev)
{
    dev->reg_state = NETREG_DUMMY;   // never registered: it only carries NAPI instances
    set_bit(__LINK_STATE_PRESENT, &dev->state);
    set_bit(__LINK_STATE_START, &dev->state);
}

struct net_device *alloc_netdev_dummy(int sizeof_priv)
{
    return alloc_netdev(sizeof_priv, "dummy#", NET_NAME_UNKNOWN, dummy_netdev_setup);
}
