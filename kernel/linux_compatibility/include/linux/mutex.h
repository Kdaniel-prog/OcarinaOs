/* linux/mutex.h — sleeping mutual exclusion. */
#pragma once
#include <linux/types.h>
#include <linux/wait.h>
#include <linux/lockdep.h>

struct mutex {
    bool                   locked;
    struct wait_queue_head waiters;
};

#define __MUTEX_INITIALIZER(name) { .locked = false, .waiters = __WAIT_QUEUE_HEAD_INITIALIZER(name.waiters) }
#define DEFINE_MUTEX(name) struct mutex name = __MUTEX_INITIALIZER(name)

void __mutex_init(struct mutex *lock);
void mutex_lock(struct mutex *lock);
int  mutex_trylock(struct mutex *lock);
void mutex_unlock(struct mutex *lock);
bool mutex_is_locked(struct mutex *lock);

#define mutex_init(lock)                   __mutex_init(lock)
#define mutex_destroy(lock)                do { (void)(lock); } while (0)
#define mutex_lock_nested(lock, subclass)  mutex_lock(lock)
#define mutex_lock_interruptible(lock)     ({ mutex_lock(lock); 0; })
#define mutex_lock_killable(lock)          ({ mutex_lock(lock); 0; })
