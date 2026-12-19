/* kernel/net/core/network_lock.c — the network stack's recursive sleeping lock (see docs/kernel/network-stack.md, "Locking"). */
#include "network_lock.h"
#include "lib/locks/recursive_lock.h"
#include "hal/platform/serial.h"

static recursive_lock_t network_mutex = RECURSIVE_LOCK_INITIALIZER;
static int              stack_running;

void network_lock_acquire(void) {
    recursive_lock_acquire(&network_mutex);
    stack_running = 1;
}

void network_lock_release(void) { recursive_lock_release(&network_mutex); }
int network_lock_held(void) { return recursive_lock_held(&network_mutex); }
uint32_t network_lock_release_all(void) { return recursive_lock_release_all(&network_mutex); }
void network_lock_reacquire(uint32_t depth) { recursive_lock_reacquire(&network_mutex, depth); }

void network_lock_check(const char *function) {
    static const char *reported;
    if (!stack_running || network_lock_held() || reported == function) return;
    reported = function;
    serial_puts("[NET] network lock not held in ");
    serial_puts(function);
    serial_puts("\n");
}
