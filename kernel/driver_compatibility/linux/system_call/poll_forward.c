/* kernel/driver_compatibility/linux/system_call/poll_forward.c — forwards Linux wait-queue wake-ups to OcarinaOs pollers (see docs/drivers/bluetooth.md). */
#include <linux/kernel.h>
#include "driver_compatibility/linux/device_bridge.h"
#include "poll_forward.h"

static int poll_forward_wake(struct wait_queue_entry *entry, unsigned int mode, int sync, void *key)
{
    (void)mode;
    (void)sync;
    struct poll_forward *forward = entry->private;
    linux_compatibility_poll_wake(forward->kernel_queue, key ? key_to_poll(key) : ~0U);
    return 0;
}

void poll_forward_initialize(struct poll_forward *forward, void *kernel_queue)
{
    *forward = (struct poll_forward){ .kernel_queue = kernel_queue };
    for (int index = 0; index < POLL_FORWARD_QUEUES; index++) {
        init_waitqueue_func_entry(&forward->entries[index], poll_forward_wake);
        forward->entries[index].private = forward;
    }
}

static void poll_forward_attach(struct file *file, struct wait_queue_head *head, struct poll_table_struct *table)
{
    (void)file;
    struct poll_forward *forward = container_of(table, struct poll_forward_table, table)->forward;
    for (int index = 0; index < POLL_FORWARD_QUEUES; index++) {
        if (forward->heads[index] == head)
            return;
        if (!forward->heads[index]) {
            forward->heads[index] = head;
            add_wait_queue(head, &forward->entries[index]);
            return;
        }
    }
    WARN_ONCE(1, "poll: more than %d wait queues on one file\n", POLL_FORWARD_QUEUES);
}

void poll_forward_table_initialize(struct poll_forward_table *holder, struct poll_forward *forward)
{
    init_poll_funcptr(&holder->table, poll_forward_attach);
    holder->forward = forward;
}

void poll_forward_detach(struct poll_forward *forward)
{
    for (int index = 0; index < POLL_FORWARD_QUEUES; index++) {
        if (forward->heads[index])
            remove_wait_queue(forward->heads[index], &forward->entries[index]);
        forward->heads[index] = NULL;
    }
}
