/* kernel/driver_compatibility/linux/poll_forward.h — wakes an OcarinaOs poller whenever a Linux wait queue is woken (see docs/drivers/bluetooth.md). */
#pragma once
#include <linux/wait.h>
#include <linux/poll.h>

#define POLL_FORWARD_QUEUES 2   /* the most wait queues one Linux file or socket polls */

struct poll_forward {
    struct wait_queue_entry entries[POLL_FORWARD_QUEUES];
    struct wait_queue_head *heads[POLL_FORWARD_QUEUES];
    void                   *kernel_queue;   /* the kernel's linux_wait_queue_t */
};

void poll_forward_initialize(struct poll_forward *forward, void *kernel_queue);
/* A poll_table whose poll_wait attaches the forward to each queue the Linux poll registers (once per queue). */
struct poll_forward_table {
    struct poll_table_struct table;
    struct poll_forward     *forward;
};

void poll_forward_table_initialize(struct poll_forward_table *holder, struct poll_forward *forward);
/* Detaches from every queue; the kernel queue is not woken afterwards. */
void poll_forward_detach(struct poll_forward *forward);
