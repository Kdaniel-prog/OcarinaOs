/* kernel/net/core/network_lock.c — the network stack's recursive sleeping lock (see docs/kernel/network-stack.md, "Locking"). */
#include "network_lock.h"
#include "lib/locks/sleep_lock.h"
#include "hal/platform/serial.h"

static sleep_lock_t network_mutex = SLEEP_LOCK_INITIALIZER;
static thread_t    *owner;
static uint32_t     depth;
static int          stack_running;

void network_lock_acquire(void) {
    thread_t *self = sched_current();
    if (__atomic_load_n(&owner, __ATOMIC_RELAXED) == self) { depth++; return; }
    sleep_lock_acquire(&network_mutex);
    __atomic_store_n(&owner, self, __ATOMIC_RELAXED);
    depth = 1;
    stack_running = 1;
}

void network_lock_release(void) {
    if (--depth) return;
    __atomic_store_n(&owner, NULL, __ATOMIC_RELAXED);
    sleep_lock_release(&network_mutex);
}

int network_lock_held(void) { return __atomic_load_n(&owner, __ATOMIC_RELAXED) == sched_current(); }

uint32_t network_lock_release_all(void) {
    if (!network_lock_held()) return 0;
    uint32_t held = depth;
    depth = 1;
    network_lock_release();
    return held;
}

void network_lock_reacquire(uint32_t held) {
    if (!held) return;
    network_lock_acquire();
    depth = held;
}

void network_lock_check(const char *function) {
    static const char *reported;
    if (!stack_running || network_lock_held() || reported == function) return;
    reported = function;
    serial_puts("[NET] network lock not held in ");
    serial_puts(function);
    serial_puts("\n");
}
