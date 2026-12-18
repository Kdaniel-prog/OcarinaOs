/* kernel/net/core/network_lock.h — the network stack's own lock, instead of the kernel lock (see docs/kernel/network-stack.md, "Locking"). */
#pragma once
#include <stdint.h>

/* Recursive sleeping mutex, FIFO hand-off; thread context only, never in interrupt handlers or under a spinlock. */
void     network_lock_acquire(void);
void     network_lock_release(void);
int      network_lock_held(void);
/* Drops every level before a sleep and returns the depth (0 when not held); network_lock_reacquire takes it back. */
uint32_t network_lock_release_all(void);
void     network_lock_reacquire(uint32_t depth);
/* Logs a function that runs without the lock (a repeat of the last one is not logged again); the smoke test fails on it. */
#define network_lock_assert_held() network_lock_check(__func__)
void     network_lock_check(const char *function);
