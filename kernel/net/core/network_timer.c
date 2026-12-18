/* kernel/net/core/network_timer.c — stack timers: one AVL tree by deadline under the network lock, no per-tick scan (see docs/drivers/network.md). */
#include "network_timer.h"
#include "net.h"
#include "network_lock.h"

static int timer_less(const balanced_tree_node_t *first, const balanced_tree_node_t *second) {
    const network_timer_t *first_timer = BALANCED_TREE_ENTRY(first, network_timer_t, node);
    const network_timer_t *second_timer = BALANCED_TREE_ENTRY(second, network_timer_t, node);
    if (first_timer->deadline != second_timer->deadline) return first_timer->deadline < second_timer->deadline;
    return first_timer < second_timer;
}

static balanced_tree_t timer_tree = { .root = NULL, .less = timer_less, .update = NULL };

void network_timer_initialize(network_timer_t *timer, void (*expire)(network_timer_t *timer)) {
    timer->node.left = timer->node.right = NULL;
    timer->node.height = 0;
    timer->deadline = 0;
    timer->expire = expire;
    timer->armed = 0;
}

void network_timer_cancel(network_timer_t *timer) {
    network_lock_assert_held();
    if (!timer->armed) return;
    balanced_tree_remove(&timer_tree, &timer->node);
    timer->armed = 0;
}

void network_timer_arm(network_timer_t *timer, uint64_t deadline) {
    network_lock_assert_held();
    network_timer_cancel(timer);
    timer->deadline = deadline;
    balanced_tree_insert(&timer_tree, &timer->node);
    timer->armed = 1;
    if (balanced_tree_first(&timer_tree) == &timer->node) network_request_service();
}

void network_timer_arm_in(network_timer_t *timer, uint64_t milliseconds) {
    network_timer_arm(timer, network_milliseconds() + milliseconds);
}

void network_timers_run(uint64_t now) {
    balanced_tree_node_t *first;
    while ((first = balanced_tree_first(&timer_tree))) {
        network_timer_t *timer = BALANCED_TREE_ENTRY(first, network_timer_t, node);
        if (timer->deadline > now) return;
        network_timer_cancel(timer);
        timer->expire(timer);
    }
}

uint64_t network_timers_next_deadline(void) {
    balanced_tree_node_t *first = balanced_tree_first(&timer_tree);
    return first ? BALANCED_TREE_ENTRY(first, network_timer_t, node)->deadline : 0;
}
