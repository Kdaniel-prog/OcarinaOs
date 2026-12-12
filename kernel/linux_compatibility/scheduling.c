/* kernel/linux_compatibility/scheduling.c — tasks, wait queues, completions, mutexes and rwsems over OcarinaOs threads. */
#include <linux/sched.h>
#include <linux/wait.h>
#include <linux/completion.h>
#include <linux/mutex.h>
#include <linux/rwsem.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/bug.h>
#include "kernel_bridge.h"

static void task_trampoline(void *argument)
{
    struct task_struct *task = argument;
    task->entry(task->argument);
    kfree(task);
}

struct task_struct *linux_compatibility_task_start(void (*entry)(void *argument), void *argument, const char *name)
{
    struct task_struct *task = kzalloc(sizeof(*task), GFP_KERNEL);
    if (!task)
        return NULL;
    task->__state = TASK_RUNNING;
    task->entry = entry;
    task->argument = argument;
    strscpy(task->comm, name, sizeof(task->comm));
    task->kernel_thread = linux_compatibility_thread_start(task_trampoline, task);
    if (!task->kernel_thread) {
        kfree(task);
        return NULL;
    }
    return task;
}

struct task_struct *get_current(void)
{
    struct task_struct *task = linux_compatibility_thread_argument();
    BUG_ON(!task);
    return task;
}

void schedule(void)
{
    if (READ_ONCE(current->__state) != TASK_RUNNING)
        linux_compatibility_thread_block();
    else
        linux_compatibility_thread_yield();
}

int wake_up_process(struct task_struct *task)
{
    if (READ_ONCE(task->__state) == TASK_RUNNING)
        return 0;
    WRITE_ONCE(task->__state, TASK_RUNNING);
    linux_compatibility_thread_wake(task->kernel_thread);
    return 1;
}

void yield(void)
{
    linux_compatibility_thread_yield();
}

int _cond_resched(void)
{
    linux_compatibility_thread_yield();
    return 1;
}

void __init_waitqueue_head(struct wait_queue_head *head)
{
    spin_lock_init(&head->lock);
    INIT_LIST_HEAD(&head->head);
}

int default_wake_function(struct wait_queue_entry *entry, unsigned int mode, int flags, void *key)
{
    (void)flags;
    (void)key;
    struct task_struct *task = entry->private;
    if (!(READ_ONCE(task->__state) & mode))
        return 0;
    return wake_up_process(task);
}

int autoremove_wake_function(struct wait_queue_entry *entry, unsigned int mode, int flags, void *key)
{
    int woken = default_wake_function(entry, mode, flags, key);
    if (woken)
        list_del_init(&entry->entry);
    return woken;
}

void init_wait_entry(struct wait_queue_entry *entry, int flags)
{
    entry->flags = flags;
    entry->private = current;
    entry->func = autoremove_wake_function;
    INIT_LIST_HEAD(&entry->entry);
}

static void wait_queue_insert(struct wait_queue_head *head, struct wait_queue_entry *entry)
{
    if (entry->flags & WQ_FLAG_EXCLUSIVE)
        list_add_tail(&entry->entry, &head->head);
    else
        list_add(&entry->entry, &head->head);
}

void add_wait_queue(struct wait_queue_head *head, struct wait_queue_entry *entry)
{
    unsigned long flags;
    spin_lock_irqsave(&head->lock, flags);
    entry->flags &= ~WQ_FLAG_EXCLUSIVE;
    wait_queue_insert(head, entry);
    spin_unlock_irqrestore(&head->lock, flags);
}

void add_wait_queue_exclusive(struct wait_queue_head *head, struct wait_queue_entry *entry)
{
    unsigned long flags;
    spin_lock_irqsave(&head->lock, flags);
    entry->flags |= WQ_FLAG_EXCLUSIVE;
    wait_queue_insert(head, entry);
    spin_unlock_irqrestore(&head->lock, flags);
}

void remove_wait_queue(struct wait_queue_head *head, struct wait_queue_entry *entry)
{
    unsigned long flags;
    spin_lock_irqsave(&head->lock, flags);
    list_del_init(&entry->entry);
    spin_unlock_irqrestore(&head->lock, flags);
}

long prepare_to_wait_event(struct wait_queue_head *head, struct wait_queue_entry *entry, int state)
{
    unsigned long flags;
    spin_lock_irqsave(&head->lock, flags);
    if (list_empty(&entry->entry))
        wait_queue_insert(head, entry);
    set_current_state(state);
    spin_unlock_irqrestore(&head->lock, flags);
    return 0;
}

void prepare_to_wait(struct wait_queue_head *head, struct wait_queue_entry *entry, int state)
{
    entry->flags &= ~WQ_FLAG_EXCLUSIVE;
    prepare_to_wait_event(head, entry, state);
}

void prepare_to_wait_exclusive(struct wait_queue_head *head, struct wait_queue_entry *entry, int state)
{
    entry->flags |= WQ_FLAG_EXCLUSIVE;
    prepare_to_wait_event(head, entry, state);
}

void finish_wait(struct wait_queue_head *head, struct wait_queue_entry *entry)
{
    unsigned long flags;
    __set_current_state(TASK_RUNNING);
    if (!list_empty(&entry->entry)) {
        spin_lock_irqsave(&head->lock, flags);
        list_del_init(&entry->entry);
        spin_unlock_irqrestore(&head->lock, flags);
    }
}

void __wake_up(struct wait_queue_head *head, unsigned int mode, int exclusive_count, void *key)
{
    struct wait_queue_entry *entry, *next;
    unsigned long flags;
    spin_lock_irqsave(&head->lock, flags);
    list_for_each_entry_safe(entry, next, &head->head, entry) {
        unsigned int entry_flags = entry->flags;
        int woken = entry->func(entry, mode, 0, key);
        if (woken < 0)
            break;
        if (woken && (entry_flags & WQ_FLAG_EXCLUSIVE) && !--exclusive_count)
            break;
    }
    spin_unlock_irqrestore(&head->lock, flags);
}

static bool completion_consume(struct completion *completion)
{
    unsigned long flags;
    bool consumed = false;
    spin_lock_irqsave(&completion->wait.lock, flags);
    if (completion->done) {
        if (completion->done != UINT_MAX)
            completion->done--;
        consumed = true;
    }
    spin_unlock_irqrestore(&completion->wait.lock, flags);
    return consumed;
}

void complete(struct completion *completion)
{
    unsigned long flags;
    spin_lock_irqsave(&completion->wait.lock, flags);
    if (completion->done != UINT_MAX)
        completion->done++;
    spin_unlock_irqrestore(&completion->wait.lock, flags);
    wake_up(&completion->wait);
}

void complete_all(struct completion *completion)
{
    unsigned long flags;
    spin_lock_irqsave(&completion->wait.lock, flags);
    completion->done = UINT_MAX;
    spin_unlock_irqrestore(&completion->wait.lock, flags);
    wake_up_all(&completion->wait);
}

void wait_for_completion(struct completion *completion)
{
    wait_event(completion->wait, completion_consume(completion));
}

unsigned long wait_for_completion_timeout(struct completion *completion, unsigned long timeout)
{
    return wait_event_timeout(completion->wait, completion_consume(completion), timeout);
}

bool try_wait_for_completion(struct completion *completion)
{
    return completion_consume(completion);
}

bool completion_done(struct completion *completion)
{
    return READ_ONCE(completion->done) != 0;
}

void __mutex_init(struct mutex *lock)
{
    lock->locked = false;
    init_waitqueue_head(&lock->waiters);
}

int mutex_trylock(struct mutex *lock)
{
    unsigned long flags;
    int acquired = 0;
    spin_lock_irqsave(&lock->waiters.lock, flags);
    if (!lock->locked) {
        lock->locked = true;
        acquired = 1;
    }
    spin_unlock_irqrestore(&lock->waiters.lock, flags);
    return acquired;
}

void mutex_lock(struct mutex *lock)
{
    wait_event(lock->waiters, mutex_trylock(lock));
}

void mutex_unlock(struct mutex *lock)
{
    WRITE_ONCE(lock->locked, false);
    wake_up(&lock->waiters);
}

bool mutex_is_locked(struct mutex *lock)
{
    return READ_ONCE(lock->locked);
}

#define RWSEM_WRITER_HOLDS (-1L)

void __init_rwsem(struct rw_semaphore *semaphore)
{
    semaphore->count = 0;
    init_waitqueue_head(&semaphore->waiters);
}

int down_read_trylock(struct rw_semaphore *semaphore)
{
    unsigned long flags;
    int acquired = 0;
    spin_lock_irqsave(&semaphore->waiters.lock, flags);
    if (semaphore->count >= 0) {
        semaphore->count++;
        acquired = 1;
    }
    spin_unlock_irqrestore(&semaphore->waiters.lock, flags);
    return acquired;
}

int down_write_trylock(struct rw_semaphore *semaphore)
{
    unsigned long flags;
    int acquired = 0;
    spin_lock_irqsave(&semaphore->waiters.lock, flags);
    if (semaphore->count == 0) {
        semaphore->count = RWSEM_WRITER_HOLDS;
        acquired = 1;
    }
    spin_unlock_irqrestore(&semaphore->waiters.lock, flags);
    return acquired;
}

void down_read(struct rw_semaphore *semaphore)
{
    wait_event(semaphore->waiters, down_read_trylock(semaphore));
}

void down_write(struct rw_semaphore *semaphore)
{
    wait_event(semaphore->waiters, down_write_trylock(semaphore));
}

void up_read(struct rw_semaphore *semaphore)
{
    unsigned long flags;
    spin_lock_irqsave(&semaphore->waiters.lock, flags);
    semaphore->count--;
    spin_unlock_irqrestore(&semaphore->waiters.lock, flags);
    wake_up_all(&semaphore->waiters);
}

void up_write(struct rw_semaphore *semaphore)
{
    WRITE_ONCE(semaphore->count, 0);
    wake_up_all(&semaphore->waiters);
}

void downgrade_write(struct rw_semaphore *semaphore)
{
    WRITE_ONCE(semaphore->count, 1);
    wake_up_all(&semaphore->waiters);
}
