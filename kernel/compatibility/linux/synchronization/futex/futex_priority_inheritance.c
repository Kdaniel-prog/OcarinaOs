/* kernel/compatibility/linux/synchronization/futex/futex_priority_inheritance.c — PI futexes with owner hand-off; see docs/kernel/linux-abi.md ("Priority-inheritance futexes"). */
#include "futex.h"
#include "sched/sched.h"
#include "mm/heap/heap.h"
#include "lib/locks/sleep_lock.h"
#include "compatibility/linux/process/process_lock.h"
#include <stddef.h>

/* Guards every PI state, the owners' pi_states lists and PI waiters leaving their buckets (docs/kernel/linux-abi.md). */
static sleep_lock_t priority_inheritance_lock = SLEEP_LOCK_INITIALIZER;

static int32_t current_tid(void) { return (int32_t)sched_current()->tid; }

static int32_t waiter_tid(const futex_waiter_t *waiter) { return (int32_t)waiter->thread->tid; }

/* ── PI states: one per contended word, on its bucket and on its owner's list ── */

static futex_pi_state_t *state_find(futex_bucket_t *bucket, futex_key_t key) {
    for (futex_pi_state_t *state = bucket->pi_states; state; state = state->bucket_next)
        if (futex_key_equal(state->key, key)) return state;
    return NULL;
}

static void state_link_owner(futex_pi_state_t *state, linux_thread_t *owner) {
    state->owner = owner;
    state->owner_previous = NULL;
    state->owner_next = owner->pi_states;
    if (owner->pi_states) owner->pi_states->owner_previous = state;
    owner->pi_states = state;
}

static void state_unlink_owner(futex_pi_state_t *state) {
    if (state->owner_previous) state->owner_previous->owner_next = state->owner_next;
    else state->owner->pi_states = state->owner_next;
    if (state->owner_next) state->owner_next->owner_previous = state->owner_previous;
}

static futex_pi_state_t *state_create(futex_bucket_t *bucket, futex_key_t key, linux_thread_t *owner) {
    futex_pi_state_t *state = kmalloc(sizeof(futex_pi_state_t));
    if (!state) return NULL;
    *state = (futex_pi_state_t){ .key = key, .bucket_next = bucket->pi_states };
    if (bucket->pi_states) bucket->pi_states->bucket_previous = state;
    bucket->pi_states = state;
    state_link_owner(state, owner);
    return state;
}

/* Freed once nobody waits and no new owner still has to write its TID. */
static void state_release_if_unused(futex_bucket_t *bucket, futex_pi_state_t *state) {
    if (state->waiter_count || state->owner_fix_pending) return;
    state_unlink_owner(state);
    if (state->bucket_previous) state->bucket_previous->bucket_next = state->bucket_next;
    else bucket->pi_states = state->bucket_next;
    if (state->bucket_next) state->bucket_next->bucket_previous = state->bucket_previous;
    kfree(state);
}

/* The longest waiter (FIFO; Linux orders by priority, which is equal for all SCHED_OTHER threads). */
static futex_waiter_t *state_first_waiter(futex_bucket_t *bucket, const futex_pi_state_t *state) {
    spinlock_acquire(&bucket->lock);
    futex_waiter_t *waiter = bucket->head;
    while (waiter && waiter->pi_state != state) waiter = waiter->next;
    spinlock_release(&bucket->lock);
    return waiter;
}

/* The waiter leaves the bucket owning the word; fix_word: it writes its own TID (owner exit, Linux fixup_pi_owner). */
static void hand_off(futex_bucket_t *bucket, futex_pi_state_t *state, futex_waiter_t *waiter, int fix_word) {
    spinlock_acquire(&bucket->lock);
    futex_bucket_remove(bucket, waiter);
    spinlock_release(&bucket->lock);
    state->waiter_count--;
    state_unlink_owner(state);
    state_link_owner(state, waiter->thread->linux_thread);
    state->owner_fix_pending = fix_word;
    waiter->fix_owner_word = (uint8_t)fix_word;
    waiter->woken = 1;
    sched_wake(waiter->thread);
    state_release_if_unused(bucket, state);
}

static void waiter_queue(futex_bucket_t *bucket, futex_pi_state_t *state, futex_waiter_t *waiter) {
    waiter->pi_state = state;
    waiter->bitset = 0;
    state->waiter_count++;
    spinlock_acquire(&bucket->lock);
    futex_bucket_append(bucket, waiter);
    spinlock_release(&bucket->lock);
}

/* ── The lock word: compare-and-exchange loops on user memory ── */

/* Replaces the word while its owner TID is still owner_tid; -EAGAIN when someone else owns it now. */
static int word_replace_owned(uint64_t address, int32_t owner_tid, uint32_t new_value) {
    uint32_t current;
    if (get_user(current, address) < 0) return -EFAULT;
    while ((current & FUTEX_TID_MASK) == (uint32_t)owner_tid) {
        uint32_t observed = current;
        if (user_compare_exchange_uint32(address, &observed, new_value) < 0) return -EFAULT;
        if (observed == current) return 0;
        current = observed;
    }
    return -EAGAIN;
}

/* After an exit hand-off: keep OWNER_DIED, set our TID and FUTEX_WAITERS (Linux fixup_pi_state_owner). */
static void word_fix_owner(uint64_t address, futex_bucket_t *bucket, futex_pi_state_t *state) {
    uint32_t current;
    if (get_user(current, address) == 0) {
        for (;;) {
            uint32_t observed = current;
            if (user_compare_exchange_uint32(address, &observed, (current & FUTEX_OWNER_DIED) | FUTEX_WAITERS |
                                             (uint32_t)current_tid()) < 0 || observed == current) break;
            current = observed;
        }
    }
    state->owner_fix_pending = 0;
    state_release_if_unused(bucket, state);
}

/* Sets FUTEX_WAITERS so the owner's unlock enters the kernel; 1 when the word changed meanwhile (retry). */
static int word_mark_waiters(uint64_t address, uint32_t current) {
    if (current & FUTEX_WAITERS) return 0;
    uint32_t observed = current;
    if (user_compare_exchange_uint32(address, &observed, current | FUTEX_WAITERS) < 0) return -EFAULT;
    return observed != current;
}

/* ── LOCK_PI, LOCK_PI2, TRYLOCK_PI (Linux futex_lock_pi) ── */

/* Who locks: the caller (LOCK_PI) or a requeued waiter (CMP_REQUEUE_PI, which never takes a free word for it). */
typedef struct lock_request {
    uint64_t    address;
    futex_key_t key;
    uint32_t    tid;
    uint8_t     try_only;
    uint8_t     requeue;
} lock_request_t;

/* A thread past its exit hand-over never owns a new state; the PI lock keeps a found owner alive (Linux attach_to_pi_owner). */
static linux_thread_t *owner_find(int32_t tid) {
    process_lock_acquire();
    linux_thread_t *owner = linux_thread_find(tid);
    if (owner && owner->pi_states_closed) owner = NULL;
    process_lock_release();
    return owner;
}

/* The owner exited: -EAGAIN when its robust-list exit changed the word meanwhile, else -ESRCH (Linux handle_exit_race). */
static int owner_gone(uint64_t address, uint32_t expected) {
    uint32_t current;
    if (get_user(current, address) < 0) return -EFAULT;
    return current == expected ? -ESRCH : -EAGAIN;
}

/* The PI state the locker must wait on; NULL with *result 0 = taken without waiting, else an errno. */
static futex_pi_state_t *lock_attempt(const lock_request_t *request, int *result) {
    uint64_t address = request->address;
    futex_bucket_t *bucket = futex_bucket_of(request->key);
    for (;;) {
        uint32_t current;
        if (get_user(current, address) < 0) { *result = -EFAULT; return NULL; }
        if ((current & FUTEX_TID_MASK) == request->tid) { *result = -EDEADLK; return NULL; }
        futex_pi_state_t *state = state_find(bucket, request->key);
        if (!state && !(current & FUTEX_TID_MASK)) {
            if (request->requeue) { *result = -EAGAIN; return NULL; }
            *result = word_replace_owned(address, 0, (current & FUTEX_OWNER_DIED) | request->tid);
            if (*result == -EAGAIN) continue;
            return NULL;
        }
        if (request->try_only) { *result = -EAGAIN; return NULL; }
        int changed = word_mark_waiters(address, current);
        if (changed < 0) { *result = changed; return NULL; }
        if (changed) continue;
        if (state) { *result = 0; return state; }
        linux_thread_t *owner = owner_find((int32_t)(current & FUTEX_TID_MASK));
        if (!owner) {
            *result = owner_gone(address, current | FUTEX_WAITERS);
            if (*result == -EAGAIN) continue;
            return NULL;
        }
        state = state_create(bucket, request->key, owner);
        *result = state ? 0 : -ENOMEM;
        return state;
    }
}

/* Sleeps without the PI lock until a hand-off, the deadline or a signal; leaves the bucket under the lock again. */
static int waiter_sleep(futex_waiter_t *waiter, uint64_t deadline) {
    sleep_lock_release(&priority_inheritance_lock);
    int result = WAIT_WOKEN;
    while (result == WAIT_WOKEN && !waiter->woken) result = linux_sleep_until(deadline);
    sleep_lock_acquire(&priority_inheritance_lock);
    futex_waiter_unqueue(waiter);
    return result;
}

/* A woken PI waiter owns the word; one that gave up leaves its state. */
static int waiter_finish(futex_waiter_t *waiter, uint64_t address) {
    futex_pi_state_t *state = waiter->pi_state;
    futex_bucket_t *bucket = futex_bucket_of(state->key);
    if (waiter->woken) {
        if (waiter->fix_owner_word) word_fix_owner(address, bucket, state);
        return 1;
    }
    state->waiter_count--;
    state_release_if_unused(bucket, state);
    return 0;
}

static int64_t lock(uint64_t address, uint64_t deadline, int try_only) {
    futex_key_t key = futex_key_lookup(address);
    if (!key.address) return -EFAULT;
    int result;
    lock_request_t request = { .address = address, .key = key, .tid = (uint32_t)current_tid(), .try_only = (uint8_t)try_only };
    futex_pi_state_t *state = lock_attempt(&request, &result);
    if (!state) return result;
    futex_waiter_t *waiter = &linux_current_thread()->futex_waiter;
    *waiter = (futex_waiter_t){ .key = key, .thread = sched_current() };
    waiter_queue(futex_bucket_of(key), state, waiter);
    int slept = waiter_sleep(waiter, deadline);
    if (waiter_finish(waiter, address)) return 0;
    return slept == WAIT_TIMED_OUT ? -ETIMEDOUT : -ERESTARTNOINTR;   /* a lock wait restarts after a handler, as on Linux */
}

/* ── UNLOCK_PI (Linux futex_unlock_pi, wake_futex_pi) ── */

static int64_t unlock(uint64_t address) {
    futex_key_t key = futex_key_lookup(address);
    if (!key.address) return -EFAULT;
    uint32_t current;
    if (get_user(current, address) < 0) return -EFAULT;
    if ((current & FUTEX_TID_MASK) != (uint32_t)current_tid()) return -EPERM;
    futex_bucket_t *bucket = futex_bucket_of(key);
    futex_pi_state_t *state = state_find(bucket, key);
    futex_waiter_t *next_owner = state ? state_first_waiter(bucket, state) : NULL;
    if (!next_owner) return word_replace_owned(address, current_tid(), 0) == -EFAULT ? -EFAULT : 0;
    int result = word_replace_owned(address, current_tid(), FUTEX_WAITERS | (uint32_t)waiter_tid(next_owner));
    if (result < 0) return result == -EAGAIN ? -EPERM : result;
    hand_off(bucket, state, next_owner, 0);
    return 0;
}

void futex_release_pi_states(linux_thread_t *thread, int thread_exits) {
    sleep_lock_acquire(&priority_inheritance_lock);
    while (thread->pi_states) {
        futex_pi_state_t *state = thread->pi_states;
        futex_bucket_t *bucket = futex_bucket_of(state->key);
        futex_waiter_t *next_owner = state_first_waiter(bucket, state);
        if (next_owner) { hand_off(bucket, state, next_owner, 1); continue; }
        state->owner_fix_pending = 0;
        state->waiter_count = 0;
        state_release_if_unused(bucket, state);
    }
    thread->pi_states_closed = thread_exits;
    sleep_lock_release(&priority_inheritance_lock);
}

/* ── WAIT_REQUEUE_PI and CMP_REQUEUE_PI (condition variables over PI mutexes) ── */

static int64_t wait_requeue(const futex_call_t *call, uint64_t deadline) {
    futex_key_t key = futex_key_lookup(call->address), target = futex_key_lookup(call->second_address);
    if (!key.address || !target.address) return -EFAULT;
    if (futex_key_equal(key, target)) return -EINVAL;
    uint32_t current;
    if (get_user(current, call->address) < 0) return -EFAULT;
    if (current != call->value) return -EAGAIN;
    futex_waiter_t *waiter = &linux_current_thread()->futex_waiter;
    *waiter = (futex_waiter_t){ .key = key, .bitset = FUTEX_BITSET_MATCH_ANY, .thread = sched_current(),
                                .requeue_target = target, .requeue_priority_inheritance = 1 };
    futex_bucket_t *bucket = futex_bucket_of(key);
    spinlock_acquire(&bucket->lock);
    futex_bucket_append(bucket, waiter);
    spinlock_release(&bucket->lock);
    int slept = waiter_sleep(waiter, deadline);
    if (waiter->woken && waiter->lock_acquired) return 0;
    if (!waiter->pi_state) {
        if (waiter->woken) return -EAGAIN;   /* a plain FUTEX_WAKE, not a requeue (Linux handle_early_requeue_pi_wakeup) */
        return slept == WAIT_TIMED_OUT ? -ETIMEDOUT : -ERESTARTNOINTR;
    }
    if (waiter_finish(waiter, call->second_address)) return 0;
    return slept == WAIT_TIMED_OUT ? -ETIMEDOUT : -EAGAIN;
}

/* The first waiter may take a free PI word right away (Linux futex_proxy_trylock_atomic); 1 when it did. */
static int requeue_take_for(futex_bucket_t *bucket, futex_waiter_t *waiter, uint64_t target_address) {
    if (state_find(futex_bucket_of(waiter->requeue_target), waiter->requeue_target)) return 0;
    uint32_t current;
    if (get_user(current, target_address) < 0 || (current & FUTEX_TID_MASK)) return 0;
    uint32_t owned = (current & FUTEX_OWNER_DIED) | FUTEX_WAITERS | (uint32_t)waiter_tid(waiter);
    if (word_replace_owned(target_address, 0, owned) < 0) return 0;
    spinlock_acquire(&bucket->lock);
    futex_bucket_remove(bucket, waiter);
    spinlock_release(&bucket->lock);
    waiter->lock_acquired = 1;
    waiter->woken = 1;
    sched_wake(waiter->thread);
    return 1;
}

/* Moves a WAIT_REQUEUE_PI waiter onto the PI word as an ordinary PI waiter. */
static int requeue_move(futex_bucket_t *bucket, futex_waiter_t *waiter, uint64_t target_address) {
    int result;
    lock_request_t request = { .address = target_address, .key = waiter->requeue_target, .tid = (uint32_t)waiter_tid(waiter),
                               .requeue = 1 };
    futex_pi_state_t *state = lock_attempt(&request, &result);
    if (!state) return result < 0 ? result : -EAGAIN;
    spinlock_acquire(&bucket->lock);
    futex_bucket_remove(bucket, waiter);
    spinlock_release(&bucket->lock);
    waiter->key = waiter->requeue_target;
    waiter_queue(futex_bucket_of(waiter->requeue_target), state, waiter);
    return 0;
}

/* The first waiter on key, which leaves only under the PI lock once checked here; *mismatch: it does not wait for target. */
static futex_waiter_t *requeue_next(futex_bucket_t *bucket, futex_key_t key, futex_key_t target, int *mismatch) {
    spinlock_acquire(&bucket->lock);
    futex_waiter_t *waiter = bucket->head;
    while (waiter && !futex_key_equal(waiter->key, key)) waiter = waiter->next;
    *mismatch = waiter && (!waiter->requeue_priority_inheritance || !futex_key_equal(waiter->requeue_target, target));
    spinlock_release(&bucket->lock);
    return waiter;
}

static int64_t compare_requeue(const futex_call_t *call) {
    int requeue_count = (int)(uint32_t)call->timeout_or_count;
    if (call->value != 1 || requeue_count < 0) return -EINVAL;
    int result = futex_address_check(call->second_address);
    if (result < 0) return result;
    futex_key_t key = futex_key_lookup(call->address), target = futex_key_lookup(call->second_address);
    if (!key.address || !target.address) return -EFAULT;
    if (futex_key_equal(key, target)) return -EINVAL;
    uint32_t current;
    if (get_user(current, call->address) < 0) return -EFAULT;
    if (current != call->third_value) return -EAGAIN;
    futex_bucket_t *bucket = futex_bucket_of(key);
    int handled = 0, requeued = 0, mismatch;
    for (futex_waiter_t *waiter; (waiter = requeue_next(bucket, key, target, &mismatch));) {
        if (mismatch) return handled ? handled : -EINVAL;
        if (!handled && requeue_take_for(bucket, waiter, call->second_address)) { handled++; continue; }
        if (requeued == requeue_count) break;
        result = requeue_move(bucket, waiter, call->second_address);
        if (result < 0) return handled ? handled : result;
        handled++;
        requeued++;
    }
    return handled;
}

/* LOCK_PI takes an absolute CLOCK_REALTIME timeout, LOCK_PI2 and WAIT_REQUEUE_PI CLOCK_MONOTONIC unless FUTEX_CLOCK_REALTIME. */
static int deadline_of(const futex_call_t *call, uint64_t *deadline) {
    *deadline = 0;
    if (!call->timeout_or_count) return 0;
    struct timespec timeout;
    if (copy_from_user(&timeout, call->timeout_or_count, sizeof(timeout)) < 0) return -EFAULT;
    if (!linux_timespec_valid(&timeout)) return -EINVAL;
    *deadline = linux_deadline_nanoseconds(&timeout, call->command == FUTEX_LOCK_PI ? CLOCK_REALTIME : call->clock, 1);
    return 0;
}

static int64_t command_run(const futex_call_t *call) {
    int with_realtime_flag = call->command == FUTEX_LOCK_PI2 || call->command == FUTEX_WAIT_REQUEUE_PI;
    if (call->clock == CLOCK_REALTIME && !with_realtime_flag) return -ENOSYS;
    int result = futex_address_check(call->address);
    if (result < 0) return result;
    uint64_t deadline = 0;
    switch (call->command) {
    case FUTEX_LOCK_PI:
    case FUTEX_LOCK_PI2:
        result = deadline_of(call, &deadline);
        return result < 0 ? result : lock(call->address, deadline, 0);
    case FUTEX_TRYLOCK_PI:      return lock(call->address, 0, 1);
    case FUTEX_UNLOCK_PI:       return unlock(call->address);
    case FUTEX_WAIT_REQUEUE_PI:
        result = deadline_of(call, &deadline);
        if (result == 0) result = futex_address_check(call->second_address);
        return result < 0 ? result : wait_requeue(call, deadline);
    default:                    return compare_requeue(call);
    }
}

int64_t futex_priority_inheritance_command(const futex_call_t *call) {
    sleep_lock_acquire(&priority_inheritance_lock);
    int64_t result = command_run(call);
    sleep_lock_release(&priority_inheritance_lock);
    return result;
}
