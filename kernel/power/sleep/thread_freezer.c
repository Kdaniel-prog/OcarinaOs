/* kernel/power/sleep/thread_freezer.c — kernel threads that drive devices park between jobs while devices sleep (Linux freezable kthreads, see docs/drivers/sleep.md). */
#include "thread_freezer.h"
#include "hal/platform/serial.h"
#include "hal/cpu/spinlock.h"
#include "sched/sched.h"

#define EBUSY                      16
#define FREEZABLE_THREADS_MAXIMUM  4

static spinlock_t    registration_lock = SPINLOCK_INITIALIZER;   /* guards work_queues and registered_count */
static wait_queue_t *work_queues[FREEZABLE_THREADS_MAXIMUM];
static uint32_t      registered_count;
static uint32_t      parked_count;
static uint32_t      freezing;
static wait_queue_t  parked_waiters = WAIT_QUEUE_INITIALIZER;   /* the freezer and the thaw wait here for the count */
static wait_queue_t  thaw_waiters = WAIT_QUEUE_INITIALIZER;     /* parked threads wait here */

void system_sleep_freezable_register(wait_queue_t *work_queue) {
    uint64_t flags = spinlock_acquire_save(&registration_lock);
    uint32_t slot = registered_count;
    if (slot < FREEZABLE_THREADS_MAXIMUM) {
        work_queues[slot] = work_queue;
        __atomic_store_n(&registered_count, slot + 1, __ATOMIC_RELEASE);
    }
    spinlock_release_restore(&registration_lock, flags);
    if (slot == FREEZABLE_THREADS_MAXIMUM) serial_puts("[sleep] too many freezable kernel threads\n");
}

int system_sleep_freezing(void) { return __atomic_load_n(&freezing, __ATOMIC_ACQUIRE) != 0; }

static int thawed(void *context) {
    (void)context;
    return !system_sleep_freezing();
}

void system_sleep_freezer_point(void) {
    if (!system_sleep_freezing()) return;
    __atomic_add_fetch(&parked_count, 1, __ATOMIC_ACQ_REL);
    wait_queue_wake_all(&parked_waiters);
    wait_queue_wait(&thaw_waiters, thawed, NULL);
    __atomic_sub_fetch(&parked_count, 1, __ATOMIC_ACQ_REL);
    wait_queue_wake_all(&parked_waiters);
}

static int all_parked(void *context) {
    (void)context;
    return __atomic_load_n(&parked_count, __ATOMIC_ACQUIRE) == __atomic_load_n(&registered_count, __ATOMIC_ACQUIRE);
}

static int none_parked(void *context) {
    (void)context;
    return __atomic_load_n(&parked_count, __ATOMIC_ACQUIRE) == 0;
}

/* Every parked thread has left before the call returns, so the next freeze counts from zero. */
void kernel_threads_thaw(void) {
    __atomic_store_n(&freezing, 0, __ATOMIC_RELEASE);
    wait_queue_wake_all(&thaw_waiters);
    wait_queue_wait(&parked_waiters, none_parked, NULL);
}

int kernel_threads_freeze(uint64_t deadline_tick) {
    __atomic_store_n(&freezing, 1, __ATOMIC_RELEASE);
    uint64_t flags = spinlock_acquire_save(&registration_lock);
    for (uint32_t index = 0; index < registered_count; index++) wait_queue_wake_all(work_queues[index]);
    spinlock_release_restore(&registration_lock, flags);
    if (wait_queue_wait_timeout(&parked_waiters, all_parked, NULL, deadline_tick)) return 0;
    serial_puts("[sleep] a kernel thread did not park\n");
    kernel_threads_thaw();
    return -EBUSY;
}
