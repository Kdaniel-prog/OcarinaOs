/* kernel/driver_compatibility/linux/runtime/synchronization.c — bit waits and woken waits over the shim's wait queues. */
#include <linux/wait.h>
#include <linux/wait_bit.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/jiffies.h>
#include <linux/mutex.h>
#include <linux/hash.h>
#include <linux/init.h>
#include "driver_compatibility/linux/internal.h"

#define BIT_WAIT_TABLE_BITS 5   /* 32 queues hashed by word and bit, like Linux's bit_wait_table */

static struct wait_queue_head bit_wait_table[1 << BIT_WAIT_TABLE_BITS];

/* ── Bit waits ────────────────────────────────────────────────────────────────────────────────────── */

static struct wait_queue_head *bit_wait_queue(const unsigned long *word, int bit)
{
    return &bit_wait_table[hash_long((unsigned long)word ^ (unsigned long)bit, BIT_WAIT_TABLE_BITS)];
}

static int __init bit_wait_table_initialize(void)
{
    for (size_t index = 0; index < ARRAY_SIZE(bit_wait_table); index++)
        init_waitqueue_head(&bit_wait_table[index]);
    return 0;
}
pure_initcall(bit_wait_table_initialize);

static int bit_wait_loop(struct wait_bit_key *key, wait_bit_action_f *action, unsigned int mode)
{
    struct wait_queue_head *queue = bit_wait_queue(key->flags, key->bit_nr);
    DEFINE_WAIT(wait);
    int result = 0;
    while (!result && test_bit(key->bit_nr, key->flags)) {
        prepare_to_wait(queue, &wait, mode);
        if (test_bit(key->bit_nr, key->flags))
            result = action(key, (int)mode);
    }
    finish_wait(queue, &wait);
    return result;
}

int out_of_line_wait_on_bit(unsigned long *word, int bit, wait_bit_action_f *action, unsigned int mode)
{
    struct wait_bit_key key = { .flags = word, .bit_nr = bit };
    return bit_wait_loop(&key, action, mode);
}

int out_of_line_wait_on_bit_timeout(unsigned long *word, int bit, wait_bit_action_f *action, unsigned int mode,
                                    unsigned long timeout)
{
    struct wait_bit_key key = { .flags = word, .bit_nr = bit, .timeout = jiffies + timeout };
    return bit_wait_loop(&key, action, mode);
}

int bit_wait(struct wait_bit_key *key, int mode)
{
    (void)key;
    schedule();
    return signal_pending_state((unsigned int)mode, current) ? -EINTR : 0;
}

int bit_wait_timeout(struct wait_bit_key *key, int mode)
{
    unsigned long now = READ_ONCE(jiffies);
    if (time_after_eq(now, key->timeout))
        return -EAGAIN;
    schedule_timeout((long)(key->timeout - now));
    return signal_pending_state((unsigned int)mode, current) ? -EINTR : 0;
}

void wake_up_bit(unsigned long *word, int bit)
{
    wake_up_all(bit_wait_queue(word, bit));
}

/* ── Woken waits (sk_wait_event, rfcomm) ──────────────────────────────────────────────────────────── */

long wait_woken(struct wait_queue_entry *entry, unsigned int mode, long timeout)
{
    linux_compatibility_set_current_state(mode);
    if (!(entry->flags & WQ_FLAG_WOKEN))
        timeout = schedule_timeout(timeout);
    __set_current_state(TASK_RUNNING);
    WRITE_ONCE(entry->flags, entry->flags & ~WQ_FLAG_WOKEN);
    return timeout;
}

int woken_wake_function(struct wait_queue_entry *entry, unsigned int mode, int sync, void *key)
{
    WRITE_ONCE(entry->flags, entry->flags | WQ_FLAG_WOKEN);
    return default_wake_function(entry, mode, sync, key);
}

void __wake_up_sync_key(struct wait_queue_head *head, unsigned int mode, void *key)
{
    __wake_up(head, mode, 1, key);
}
