/* kernel/hal/cpu/spinlock.h — spinlocks and interrupt-flag helpers for SMP-safe kernel data (see docs/drivers/platform.md). */
#pragma once
#include <stdint.h>

#define RFLAGS_INTERRUPT_ENABLE (1ULL << 9)

typedef struct {
    volatile uint32_t locked;
} spinlock_t;

#define SPINLOCK_INITIALIZER { 0 }

static inline uint64_t interrupts_save_and_disable(void) {
    uint64_t flags;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    return flags;
}

static inline void interrupts_restore(uint64_t flags) {
    if (flags & RFLAGS_INTERRUPT_ENABLE) __asm__ volatile("sti" ::: "memory");
    else __asm__ volatile("cli" ::: "memory");
}

static inline void spinlock_acquire(spinlock_t *lock) {
    while (__atomic_exchange_n(&lock->locked, 1, __ATOMIC_ACQUIRE))
        while (__atomic_load_n(&lock->locked, __ATOMIC_RELAXED)) __asm__ volatile("pause");
}

/* NMI and panic paths: 1 if the lock was free and is now held. */
static inline int spinlock_try_acquire(spinlock_t *lock) {
    return !__atomic_exchange_n(&lock->locked, 1, __ATOMIC_ACQUIRE);
}

static inline void spinlock_release(spinlock_t *lock) {
    __atomic_store_n(&lock->locked, 0, __ATOMIC_RELEASE);
}

/* Lock also against interrupt handlers on this CPU; returns the flags for spinlock_release_restore. */
static inline uint64_t spinlock_acquire_save(spinlock_t *lock) {
    uint64_t flags = interrupts_save_and_disable();
    spinlock_acquire(lock);
    return flags;
}

static inline void spinlock_release_restore(spinlock_t *lock, uint64_t flags) {
    spinlock_release(lock);
    interrupts_restore(flags);
}
