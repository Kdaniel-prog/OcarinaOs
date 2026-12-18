/* kernel/net/core/network_timer.h — stack timers ordered in an AVL tree and run by the network thread (see docs/drivers/network.md). */
#pragma once
#include <stdint.h>
#include "lib/data_structures/balanced_tree.h"

typedef struct network_timer {
    balanced_tree_node_t node;
    uint64_t             deadline;   // network_milliseconds()
    void               (*expire)(struct network_timer *timer);
    int                  armed;
} network_timer_t;

/* All calls hold the network lock (syscalls and the network thread); callbacks run in the network thread. */
void     network_timer_initialize(network_timer_t *timer, void (*expire)(network_timer_t *timer));
void     network_timer_arm(network_timer_t *timer, uint64_t deadline);    // O(log n), moves an armed timer
void     network_timer_arm_in(network_timer_t *timer, uint64_t milliseconds);
void     network_timer_cancel(network_timer_t *timer);                    // O(log n), no-op when not armed
void     network_timers_run(uint64_t now);
uint64_t network_timers_next_deadline(void);                              // 0 = no timer armed
