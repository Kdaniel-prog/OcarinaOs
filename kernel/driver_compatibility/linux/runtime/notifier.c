/* kernel/driver_compatibility/linux/runtime/notifier.c — raw notifier chains: priority-ordered callback lists, locked by their users. */
#include <linux/notifier.h>

int raw_notifier_chain_register(struct raw_notifier_head *chain, struct notifier_block *block)
{
    struct notifier_block **link = &chain->head;
    while (*link && (*link)->priority >= block->priority) {
        if (WARN_ONCE(*link == block, "notifier block registered twice\n"))
            return -EEXIST;
        link = &(*link)->next;
    }
    block->next = *link;
    *link = block;
    return 0;
}

int raw_notifier_chain_unregister(struct raw_notifier_head *chain, struct notifier_block *block)
{
    for (struct notifier_block **link = &chain->head; *link; link = &(*link)->next) {
        if (*link == block) {
            *link = block->next;
            return 0;
        }
    }
    return -ENOENT;
}

int raw_notifier_call_chain(struct raw_notifier_head *chain, unsigned long event, void *data)
{
    int result = NOTIFY_DONE;
    for (struct notifier_block *block = chain->head, *next; block; block = next) {
        next = block->next;
        result = block->notifier_call(block, event, data);
        if (result & NOTIFY_STOP_MASK)
            break;
    }
    return result;
}
