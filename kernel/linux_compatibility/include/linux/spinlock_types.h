/* linux/spinlock_types.h — spinlock and rwlock types. */
#pragma once

typedef struct raw_spinlock {
    volatile unsigned int locked;
} raw_spinlock_t;

typedef struct spinlock {
    struct raw_spinlock rlock;
} spinlock_t;

typedef struct {
    struct raw_spinlock rlock;
} rwlock_t;

#define __RAW_SPIN_LOCK_UNLOCKED(name) ((raw_spinlock_t){ 0 })
#define __SPIN_LOCK_UNLOCKED(name)     ((spinlock_t){ { 0 } })
#define __RW_LOCK_UNLOCKED(name)       ((rwlock_t){ { 0 } })
#define DEFINE_RAW_SPINLOCK(name)      raw_spinlock_t name = __RAW_SPIN_LOCK_UNLOCKED(name)
#define DEFINE_SPINLOCK(name)          spinlock_t name = __SPIN_LOCK_UNLOCKED(name)
#define DEFINE_RWLOCK(name)            rwlock_t name = __RW_LOCK_UNLOCKED(name)
