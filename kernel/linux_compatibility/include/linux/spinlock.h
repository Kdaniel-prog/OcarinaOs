/* linux/spinlock.h — test-and-set spinlocks; holders never sleep, as in Linux. */
#pragma once
#include <linux/types.h>
#include <linux/compiler_types.h>
#include <linux/irqflags.h>
#include <linux/spinlock_types.h>
#include <linux/lockdep.h>
#include <asm/processor.h>
#include <asm/barrier.h>

static inline void raw_spin_lock(raw_spinlock_t *lock)
{
    while (__atomic_exchange_n(&lock->locked, 1, __ATOMIC_ACQUIRE))
        while (READ_ONCE(lock->locked))
            cpu_relax();
}

static inline int raw_spin_trylock(raw_spinlock_t *lock)
{
    return !__atomic_exchange_n(&lock->locked, 1, __ATOMIC_ACQUIRE);
}

static inline void raw_spin_unlock(raw_spinlock_t *lock)
{
    __atomic_store_n(&lock->locked, 0, __ATOMIC_RELEASE);
}

#define raw_spin_lock_init(lock)                 do { *(lock) = __RAW_SPIN_LOCK_UNLOCKED(lock); } while (0)
#define raw_spin_lock_irqsave(lock, flags)       do { local_irq_save(flags); raw_spin_lock(lock); } while (0)
#define raw_spin_unlock_irqrestore(lock, flags)  do { raw_spin_unlock(lock); local_irq_restore(flags); } while (0)
#define raw_spin_lock_irq(lock)                  do { local_irq_disable(); raw_spin_lock(lock); } while (0)
#define raw_spin_unlock_irq(lock)                do { raw_spin_unlock(lock); local_irq_enable(); } while (0)

#define spin_lock_init(lock)                 do { *(lock) = __SPIN_LOCK_UNLOCKED(lock); } while (0)
#define spin_lock(lock)                      raw_spin_lock(&(lock)->rlock)
#define spin_trylock(lock)                   raw_spin_trylock(&(lock)->rlock)
#define spin_unlock(lock)                    raw_spin_unlock(&(lock)->rlock)
#define spin_lock_nested(lock, subclass)     spin_lock(lock)
#define spin_lock_bh(lock)                   spin_lock(lock)
#define spin_unlock_bh(lock)                 spin_unlock(lock)
#define spin_lock_irq(lock)                  raw_spin_lock_irq(&(lock)->rlock)
#define spin_unlock_irq(lock)                raw_spin_unlock_irq(&(lock)->rlock)
#define spin_lock_irqsave(lock, flags)       raw_spin_lock_irqsave(&(lock)->rlock, flags)
#define spin_unlock_irqrestore(lock, flags)  raw_spin_unlock_irqrestore(&(lock)->rlock, flags)
#define spin_is_locked(lock)                 (READ_ONCE((lock)->rlock.locked) != 0)
#define assert_spin_locked(lock)             do { (void)(lock); } while (0)

#define rwlock_init(lock)                    do { *(lock) = __RW_LOCK_UNLOCKED(lock); } while (0)
#define read_lock(lock)                      raw_spin_lock(&(lock)->rlock)
#define read_unlock(lock)                    raw_spin_unlock(&(lock)->rlock)
#define write_lock(lock)                     raw_spin_lock(&(lock)->rlock)
#define write_unlock(lock)                   raw_spin_unlock(&(lock)->rlock)
#define read_lock_irqsave(lock, flags)       raw_spin_lock_irqsave(&(lock)->rlock, flags)
#define read_unlock_irqrestore(lock, flags)  raw_spin_unlock_irqrestore(&(lock)->rlock, flags)
#define write_lock_irqsave(lock, flags)      raw_spin_lock_irqsave(&(lock)->rlock, flags)
#define write_unlock_irqrestore(lock, flags) raw_spin_unlock_irqrestore(&(lock)->rlock, flags)
#define read_lock_bh(lock)                   read_lock(lock)
#define read_unlock_bh(lock)                 read_unlock(lock)
#define write_lock_bh(lock)                  write_lock(lock)
#define write_unlock_bh(lock)                write_unlock(lock)
