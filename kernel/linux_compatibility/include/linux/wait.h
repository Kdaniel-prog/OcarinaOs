/* linux/wait.h — wait queues over OcarinaOs thread block/wake. */
#pragma once
#include <linux/types.h>
#include <linux/list.h>
#include <linux/spinlock.h>
#include <linux/sched.h>

#define WQ_FLAG_EXCLUSIVE 0x01

struct wait_queue_entry;
typedef int (*wait_queue_func_t)(struct wait_queue_entry *entry, unsigned int mode, int flags, void *key);

typedef struct wait_queue_entry {
    unsigned int      flags;
    void             *private;
    wait_queue_func_t func;
    struct list_head  entry;
} wait_queue_entry_t;

typedef struct wait_queue_head {
    spinlock_t       lock;
    struct list_head head;
} wait_queue_head_t;

#define __WAIT_QUEUE_HEAD_INITIALIZER(name) { .lock = __SPIN_LOCK_UNLOCKED(name.lock), .head = LIST_HEAD_INIT(name.head) }
#define DECLARE_WAIT_QUEUE_HEAD(name) struct wait_queue_head name = __WAIT_QUEUE_HEAD_INITIALIZER(name)
#define DECLARE_WAIT_QUEUE_HEAD_ONSTACK(name) DECLARE_WAIT_QUEUE_HEAD(name)

void __init_waitqueue_head(struct wait_queue_head *head);
#define init_waitqueue_head(head) __init_waitqueue_head(head)

int  default_wake_function(struct wait_queue_entry *entry, unsigned int mode, int flags, void *key);
int  autoremove_wake_function(struct wait_queue_entry *entry, unsigned int mode, int flags, void *key);
void init_wait_entry(struct wait_queue_entry *entry, int flags);
void add_wait_queue(struct wait_queue_head *head, struct wait_queue_entry *entry);
void add_wait_queue_exclusive(struct wait_queue_head *head, struct wait_queue_entry *entry);
void remove_wait_queue(struct wait_queue_head *head, struct wait_queue_entry *entry);
void prepare_to_wait(struct wait_queue_head *head, struct wait_queue_entry *entry, int state);
void prepare_to_wait_exclusive(struct wait_queue_head *head, struct wait_queue_entry *entry, int state);
long prepare_to_wait_event(struct wait_queue_head *head, struct wait_queue_entry *entry, int state);
void finish_wait(struct wait_queue_head *head, struct wait_queue_entry *entry);
void __wake_up(struct wait_queue_head *head, unsigned int mode, int exclusive_count, void *key);

#define DEFINE_WAIT_FUNC(name, function) struct wait_queue_entry name = { .private = current, \
    .func = function, .entry = LIST_HEAD_INIT((name).entry) }
#define DEFINE_WAIT(name) DEFINE_WAIT_FUNC(name, autoremove_wake_function)
#define init_waitqueue_entry(entry, task) do { (entry)->flags = 0; (entry)->private = (task); \
    (entry)->func = default_wake_function; } while (0)

#define wake_up(head)                       __wake_up(head, TASK_NORMAL, 1, NULL)
#define wake_up_nr(head, count)             __wake_up(head, TASK_NORMAL, count, NULL)
#define wake_up_all(head)                   __wake_up(head, TASK_NORMAL, 0, NULL)
#define wake_up_interruptible(head)         __wake_up(head, TASK_INTERRUPTIBLE, 1, NULL)
#define wake_up_interruptible_all(head)     __wake_up(head, TASK_INTERRUPTIBLE, 0, NULL)

static inline int waitqueue_active(struct wait_queue_head *head)
{
    return !list_empty(&head->head);
}

/* Signals never reach driver threads, so interruptible and killable waits behave like plain waits. */
#define ___wait_event(head, condition, state, exclusive, return_value, command) ({ \
    struct wait_queue_entry __wait_entry; long __return = (return_value); \
    init_wait_entry(&__wait_entry, (exclusive) ? WQ_FLAG_EXCLUSIVE : 0); \
    for (;;) { \
        prepare_to_wait_event(&(head), &__wait_entry, state); \
        if (condition) \
            break; \
        command; \
    } \
    finish_wait(&(head), &__wait_entry); \
    __return; })

#define ___wait_condition_timeout(condition) ({ \
    bool __condition = (condition); \
    if (__condition && !__return) { \
        __return = 1; \
    } \
    __condition || !__return; })

#define wait_event(head, condition) do { if (condition) break; \
    (void)___wait_event(head, condition, TASK_UNINTERRUPTIBLE, 0, 0, schedule()); } while (0)
#define wait_event_timeout(head, condition, timeout) ({ long __return = (timeout); \
    if (!___wait_condition_timeout(condition)) \
        __return = ___wait_event(head, ___wait_condition_timeout(condition), TASK_UNINTERRUPTIBLE, 0, \
                                 timeout, __return = schedule_timeout(__return)); \
    __return; })
#define wait_event_interruptible(head, condition) ({ wait_event(head, condition); 0; })
#define wait_event_killable(head, condition)      ({ wait_event(head, condition); 0; })
#define wait_event_interruptible_timeout(head, condition, timeout) wait_event_timeout(head, condition, timeout)
#define wait_event_idle(head, condition)          wait_event(head, condition)
#define wait_event_idle_timeout(head, condition, timeout) wait_event_timeout(head, condition, timeout)
