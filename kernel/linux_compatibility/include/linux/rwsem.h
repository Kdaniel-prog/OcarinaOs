/* linux/rwsem.h — sleeping reader/writer semaphores. */
#pragma once
#include <linux/types.h>
#include <linux/wait.h>

struct rw_semaphore {
    long                   count;
    struct wait_queue_head waiters;
};

#define __RWSEM_INITIALIZER(name) { .count = 0, .waiters = __WAIT_QUEUE_HEAD_INITIALIZER(name.waiters) }
#define DECLARE_RWSEM(name) struct rw_semaphore name = __RWSEM_INITIALIZER(name)

void __init_rwsem(struct rw_semaphore *semaphore);
void down_read(struct rw_semaphore *semaphore);
int  down_read_trylock(struct rw_semaphore *semaphore);
void up_read(struct rw_semaphore *semaphore);
void down_write(struct rw_semaphore *semaphore);
int  down_write_trylock(struct rw_semaphore *semaphore);
void up_write(struct rw_semaphore *semaphore);
void downgrade_write(struct rw_semaphore *semaphore);

#define init_rwsem(semaphore)                     __init_rwsem(semaphore)
#define down_read_interruptible(semaphore)        ({ down_read(semaphore); 0; })
#define down_read_killable(semaphore)             ({ down_read(semaphore); 0; })
#define down_write_killable(semaphore)            ({ down_write(semaphore); 0; })
#define down_read_nested(semaphore, subclass)     down_read(semaphore)
#define down_write_nested(semaphore, subclass)    down_write(semaphore)
