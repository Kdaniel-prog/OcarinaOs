#include "futex.h"
#include "sched/sched.h"
#include "mm/heap/heap.h"
#include "sched/kernel_lock.h"
#include "compatibility/linux/process/process_lock.h"
#include <stddef.h>

/* Hashed waiter buckets like Linux futex_hash, run without the kernel lock; see docs/kernel/linux-abi.md ("Futexes"). */

#define FUTEX_COMMAND_MASK     0x7F
#define FUTEX_BUCKET_BITS      8
#define FUTEX_BUCKET_COUNT     (1u << FUTEX_BUCKET_BITS)
#define FUTEX_HASH_MULTIPLIER  0x9E3779B97F4A7C15ULL   /* 2^64 / golden ratio (Fibonacci hashing) */
#define FUTEX_WORD_SIZE        sizeof(uint32_t)

/* FUTEX_WAKE_OP encoding (uapi/linux/futex.h): shift flag, operation, comparison, 12-bit argument, 12-bit compare argument. */
#define FUTEX_OP_ARGUMENT_SHIFT_FLAG (1u << 31)
#define FUTEX_OP_OPERATION(encoded)  (((encoded) >> 28) & 0x7)
#define FUTEX_OP_COMPARISON(encoded) (((encoded) >> 24) & 0xF)
#define FUTEX_OP_ARGUMENT(encoded)   (((encoded) >> 12) & 0xFFF)
#define FUTEX_OP_COMPARE_ARGUMENT(encoded) ((encoded) & 0xFFF)
#define FUTEX_OP_FIELD_BITS          12
#define FUTEX_OP_LARGEST_SHIFT       31
#define FUTEX_OP_SET  0
#define FUTEX_OP_ADD  1
#define FUTEX_OP_OR   2
#define FUTEX_OP_ANDN 3
#define FUTEX_OP_XOR  4
#define FUTEX_OP_CMP_EQ 0
#define FUTEX_OP_CMP_NE 1
#define FUTEX_OP_CMP_LT 2
#define FUTEX_OP_CMP_LE 3
#define FUTEX_OP_CMP_GT 4
#define FUTEX_OP_CMP_GE 5

static futex_bucket_t buckets[FUTEX_BUCKET_COUNT];

/* Called with the space held shared, so the region stays as it is. */
static futex_key_t key_of_region(address_space_t *space, uint64_t user_address) {
    memory_region_t *region = address_space_find(space, user_address);
    if (!region) return (futex_key_t){ 0 };
    if (region->kind == REGION_ANONYMOUS || region->kind == REGION_FILE_PRIVATE)
        return (futex_key_t){ .space = space, .address = user_address };
    uint64_t *pte = vmm_get_pte(space->pagemap, user_address, 0);
    uint64_t entry = pte ? __atomic_load_n(pte, __ATOMIC_ACQUIRE) : 0;
    if (!(entry & VMM_PRESENT)) return (futex_key_t){ 0 };
    return (futex_key_t){ .address = (entry & VMM_ADDRESS_MASK) | (user_address & (USER_PAGE_SIZE - 1)) };
}

/* Key of a user word (address 0 = fault); reading it first lets the page-fault hook map it. */
futex_key_t futex_key_lookup(uint64_t user_address) {
    address_space_t *space = linux_current_process()->address_space;
    uint32_t value;
    if (get_user(value, user_address) < 0) return (futex_key_t){ 0 };
    address_space_shared_acquire(space);
    futex_key_t key = key_of_region(space, user_address);
    address_space_shared_release(space);
    return key;
}

/* Linux get_futex_key: a private word needs no region lookup and no read. */
static futex_key_t word_key(uint64_t user_address, int private_word) {
    if (!private_word) return futex_key_lookup(user_address);
    return (futex_key_t){ .space = linux_current_process()->address_space, .address = user_address };
}

int futex_key_equal(futex_key_t first, futex_key_t second) {
    return first.space == second.space && first.address == second.address;
}

futex_bucket_t *futex_bucket_of(futex_key_t key) {
    uint64_t mixed = (key.address ^ ((uint64_t)key.space * FUTEX_HASH_MULTIPLIER)) * FUTEX_HASH_MULTIPLIER;
    return &buckets[mixed >> (64 - FUTEX_BUCKET_BITS)];
}

/* Linux get_futex_key: a misaligned word is EINVAL, one outside user space EFAULT. */
int futex_address_check(uint64_t address) {
    if (address & (FUTEX_WORD_SIZE - 1)) return -EINVAL;
    return user_range_valid(address, FUTEX_WORD_SIZE) ? 0 : -EFAULT;
}

void futex_bucket_append(futex_bucket_t *bucket, futex_waiter_t *waiter) {
    waiter->next = NULL;
    waiter->previous = bucket->tail;
    if (bucket->tail) bucket->tail->next = waiter; else bucket->head = waiter;
    bucket->tail = waiter;
    __atomic_store_n(&waiter->bucket, bucket, __ATOMIC_RELEASE);
}

static void bucket_unlink(futex_bucket_t *bucket, futex_waiter_t *waiter) {
    if (waiter->previous) waiter->previous->next = waiter->next; else bucket->head = waiter->next;
    if (waiter->next) waiter->next->previous = waiter->previous; else bucket->tail = waiter->previous;
}

void futex_bucket_remove(futex_bucket_t *bucket, futex_waiter_t *waiter) {
    bucket_unlink(bucket, waiter);
    __atomic_store_n(&waiter->bucket, NULL, __ATOMIC_RELEASE);
}

/* A requeue may move the waiter between buckets, so lock, re-check, retry (Linux futex_unqueue). */
void futex_waiter_unqueue(futex_waiter_t *waiter) {
    for (;;) {
        futex_bucket_t *bucket = __atomic_load_n(&waiter->bucket, __ATOMIC_ACQUIRE);
        if (!bucket) return;
        spinlock_acquire(&bucket->lock);
        int still_there = waiter->bucket == bucket;
        if (still_there) futex_bucket_remove(bucket, waiter);
        spinlock_release(&bucket->lock);
        if (still_there) return;
    }
}

/* Bucket locked; waiter->bucket clears last, so the woken thread cannot exit while sched_wake still uses it. */
static void waiter_wake(futex_bucket_t *bucket, futex_waiter_t *waiter) {
    bucket_unlink(bucket, waiter);
    waiter->woken = 1;
    sched_wake(waiter->thread);
    __atomic_store_n(&waiter->bucket, NULL, __ATOMIC_RELEASE);
}

static void waiter_queue(futex_waiter_t *waiter) {
    futex_bucket_t *bucket = futex_bucket_of(waiter->key);
    spinlock_acquire(&bucket->lock);
    futex_bucket_append(bucket, waiter);
    spinlock_release(&bucket->lock);
}

static void buckets_lock(futex_bucket_t *first, futex_bucket_t *second) {
    if (first > second) { futex_bucket_t *swap = first; first = second; second = swap; }
    spinlock_acquire(&first->lock);
    if (second != first) spinlock_acquire(&second->lock);
}

static void buckets_unlock(futex_bucket_t *first, futex_bucket_t *second) {
    spinlock_release(&first->lock);
    if (second != first) spinlock_release(&second->lock);
}

/* Queued before the word is read, so a waker either finds the waiter or its change is seen (docs/kernel/linux-abi.md). */
static int futex_wait(const futex_call_t *call, uint64_t deadline_tick, uint32_t bitset) {
    if (!bitset) return -EINVAL;
    uint64_t address = call->address;
    futex_key_t key = word_key(address, call->private_word);
    if (!key.address) return -EFAULT;
    futex_waiter_t *waiter = &linux_current_thread()->futex_waiter;
    *waiter = (futex_waiter_t){ .key = key, .bitset = bitset, .thread = sched_current() };
    waiter_queue(waiter);
    uint32_t current;
    int result = get_user(current, address) < 0 ? -EFAULT : current != call->value ? -EAGAIN : 0;
    int sleep = result == 0 ? linux_sleep(deadline_tick) : WAIT_WOKEN;
    futex_waiter_unqueue(waiter);
    if (waiter->woken) return 0;
    if (result < 0) return result;
    if (sleep == WAIT_TIMED_OUT) return -ETIMEDOUT;
    if (sleep == WAIT_INTERRUPTED) return deadline_tick ? -EINTR : -ERESTARTSYS;
    return 0;
}

static int waiter_priority_inheritance(const futex_waiter_t *waiter) {
    return waiter->pi_state || waiter->requeue_priority_inheritance;
}

/* Linux futex_wake: at least one matching waiter, even for a count <= 0; -EINVAL on a priority-inheritance waiter. */
static int futex_wake_key(futex_key_t key, int count, uint32_t bitset) {
    futex_bucket_t *bucket = futex_bucket_of(key);
    int woken = 0;
    spinlock_acquire(&bucket->lock);
    for (futex_waiter_t *waiter = bucket->head, *following; waiter && woken < (count > 0 ? count : 1); waiter = following) {
        following = waiter->next;
        if (!futex_key_equal(waiter->key, key) || !(waiter->bitset & bitset)) continue;
        if (waiter_priority_inheritance(waiter)) {
            woken = -EINVAL;
            break;
        }
        waiter_wake(bucket, waiter);
        woken++;
    }
    spinlock_release(&bucket->lock);
    return woken;
}

int futex_wake_address(uint64_t user_address, int count) {
    futex_key_t key = futex_key_lookup(user_address);
    return key.address ? futex_wake_key(key, count, FUTEX_BITSET_MATCH_ANY) : 0;
}

/* Linux futex_get_value_locked: with interrupts off a fault fails instead of sleeping under a bucket lock. */
static int value_read_locked(uint64_t address, uint32_t *value) {
    uint64_t flags = interrupts_save_and_disable();
    int result = get_user(*value, address);
    interrupts_restore(flags);
    return result;
}

/* Both buckets locked: wake count waiters, move up to requeue_count more to the second key; returns both together. */
static int requeue_waiters(const futex_call_t *call, futex_key_t key, futex_key_t second_key) {
    int count = (int)call->value, requeue_count = (int)(uint32_t)call->timeout_or_count;
    futex_bucket_t *bucket = futex_bucket_of(key), *second_bucket = futex_bucket_of(second_key);
    int handled = 0;
    for (futex_waiter_t *waiter = bucket->head, *following; waiter; waiter = following) {
        following = waiter->next;
        if (handled - count >= requeue_count) break;
        if (!futex_key_equal(waiter->key, key)) continue;
        if (waiter_priority_inheritance(waiter)) return -EINVAL;
        if (++handled <= count) { waiter_wake(bucket, waiter); continue; }
        futex_bucket_remove(bucket, waiter);
        waiter->key = second_key;
        futex_bucket_append(second_bucket, waiter);
    }
    return handled;
}

/* Linux futex_requeue: the compare runs under both bucket locks; a fault there is resolved unlocked and the call retried. */
static int64_t futex_requeue(const futex_call_t *call) {
    if ((int)call->value < 0 || (int)(uint32_t)call->timeout_or_count < 0) return -EINVAL;
    int result = futex_address_check(call->second_address);
    if (result < 0) return result;
    for (;;) {
        futex_key_t key = word_key(call->address, call->private_word);
        futex_key_t second_key = word_key(call->second_address, call->private_word);
        if (!key.address || !second_key.address) return -EFAULT;
        futex_bucket_t *bucket = futex_bucket_of(key), *second_bucket = futex_bucket_of(second_key);
        buckets_lock(bucket, second_bucket);
        uint32_t current = call->third_value;
        int fault = call->command == FUTEX_CMP_REQUEUE ? value_read_locked(call->address, &current) : 0;
        int64_t handled = fault < 0 ? 0 : current != call->third_value ? -EAGAIN : requeue_waiters(call, key, second_key);
        buckets_unlock(bucket, second_bucket);
        if (fault == 0) return handled;
        if (get_user(current, call->address) < 0) return -EFAULT;
    }
}

static int32_t sign_extend_field(uint32_t field) {
    return (int32_t)(field << (32 - FUTEX_OP_FIELD_BITS)) >> (32 - FUTEX_OP_FIELD_BITS);
}

static int operation_known(uint32_t operation) { return operation <= FUTEX_OP_XOR; }

static uint32_t operation_result(uint32_t operation, uint32_t old_value, uint32_t argument) {
    switch (operation) {
    case FUTEX_OP_SET:  return argument;
    case FUTEX_OP_ADD:  return old_value + argument;
    case FUTEX_OP_OR:   return old_value | argument;
    case FUTEX_OP_ANDN: return old_value & ~argument;
    default:            return old_value ^ argument;
    }
}

/* A lock cmpxchg loop on the user word (Linux arch_futex_atomic_op_inuser); a fault or read-only page gives -EFAULT. */
static int atomic_operation(uint64_t address, uint32_t operation, uint32_t argument, uint32_t *old_value) {
    uint32_t observed;
    if (get_user(observed, address) < 0) return -EFAULT;
    for (;;) {
        uint32_t expected = observed;
        if (user_compare_exchange_uint32(address, &observed, operation_result(operation, expected, argument)) < 0) return -EFAULT;
        if (observed == expected) break;
    }
    *old_value = observed;
    return 0;
}

static int comparison_holds(uint32_t comparison, int32_t old_value, int32_t compare_argument) {
    switch (comparison) {
    case FUTEX_OP_CMP_EQ: return old_value == compare_argument;
    case FUTEX_OP_CMP_NE: return old_value != compare_argument;
    case FUTEX_OP_CMP_LT: return old_value <  compare_argument;
    case FUTEX_OP_CMP_LE: return old_value <= compare_argument;
    case FUTEX_OP_CMP_GT: return old_value >  compare_argument;
    case FUTEX_OP_CMP_GE: return old_value >= compare_argument;
    default:              return -ENOSYS;
    }
}

/* Linux futex_atomic_op_inuser: 1 or 0 for the comparison, or a negative errno. A shift outside 0..31 is masked like Linux. */
static int apply_encoded_operation(uint64_t address, uint32_t encoded) {
    int32_t argument = sign_extend_field(FUTEX_OP_ARGUMENT(encoded));
    if (encoded & FUTEX_OP_ARGUMENT_SHIFT_FLAG) argument = (int32_t)(1u << ((uint32_t)argument & FUTEX_OP_LARGEST_SHIFT));
    if (!operation_known(FUTEX_OP_OPERATION(encoded))) return -ENOSYS;
    uint32_t old_value;
    int result = atomic_operation(address, FUTEX_OP_OPERATION(encoded), (uint32_t)argument, &old_value);
    if (result < 0) return result;
    return comparison_holds(FUTEX_OP_COMPARISON(encoded), (int32_t)old_value,
                            sign_extend_field(FUTEX_OP_COMPARE_ARGUMENT(encoded)));
}

static int64_t futex_wake_operation(const futex_call_t *call) {
    int result = futex_address_check(call->second_address);
    if (result < 0) return result;
    futex_key_t key = word_key(call->address, call->private_word);
    futex_key_t second_key = word_key(call->second_address, call->private_word);
    if (!key.address || !second_key.address) return -EFAULT;
    int condition = apply_encoded_operation(call->second_address, call->third_value);
    if (condition < 0) return condition;
    int woken = futex_wake_key(key, (int)call->value, FUTEX_BITSET_MATCH_ANY);
    if (woken < 0 || !condition) return woken;
    int second_woken = futex_wake_key(second_key, (int)(uint32_t)call->timeout_or_count, FUTEX_BITSET_MATCH_ANY);
    return second_woken < 0 ? second_woken : woken + second_woken;
}

/* FUTEX_WAIT takes a relative timeout, FUTEX_WAIT_BITSET an absolute one; only the latter may use CLOCK_REALTIME. */
static int64_t futex_wait_command(const futex_call_t *call) {
    if (call->clock == CLOCK_REALTIME && call->command != FUTEX_WAIT_BITSET) return -ENOSYS;
    uint64_t deadline_tick = 0;
    if (call->timeout_or_count) {
        struct timespec timeout;
        if (copy_from_user(&timeout, call->timeout_or_count, sizeof(timeout)) < 0) return -EFAULT;
        if (!linux_timespec_valid(&timeout)) return -EINVAL;
        deadline_tick = linux_deadline_from_timespec(&timeout, call->clock, call->command == FUTEX_WAIT_BITSET);
    }
    int result = futex_address_check(call->address);
    if (result < 0) return result;
    uint32_t bitset = call->command == FUTEX_WAIT ? FUTEX_BITSET_MATCH_ANY : call->third_value;
    return futex_wait(call, deadline_tick, bitset);
}

static int64_t futex_wake_command(const futex_call_t *call) {
    uint32_t bitset = call->command == FUTEX_WAKE ? FUTEX_BITSET_MATCH_ANY : call->third_value;
    if (!bitset) return -EINVAL;
    int result = futex_address_check(call->address);
    if (result < 0) return result;
    futex_key_t key = word_key(call->address, call->private_word);
    return key.address ? futex_wake_key(key, (int)call->value, bitset) : -EFAULT;
}

static int64_t sys_futex(uint64_t address, uint64_t operation, uint64_t value,
                         uint64_t timeout_or_count, uint64_t second_address, uint64_t third_value) {
    futex_call_t call = {
        .address = address, .command = (uint32_t)operation & FUTEX_COMMAND_MASK, .value = (uint32_t)value,
        .timeout_or_count = timeout_or_count, .second_address = second_address, .third_value = (uint32_t)third_value,
        .clock = (operation & FUTEX_CLOCK_REALTIME) ? CLOCK_REALTIME : CLOCK_MONOTONIC,
        .private_word = (operation & FUTEX_PRIVATE_FLAG) != 0,
    };
    switch (call.command) {
    case FUTEX_WAIT:
    case FUTEX_WAIT_BITSET:  return futex_wait_command(&call);
    case FUTEX_WAKE:
    case FUTEX_WAKE_BITSET:  return futex_wake_command(&call);
    case FUTEX_REQUEUE:
    case FUTEX_CMP_REQUEUE: {
        int result = futex_address_check(address);
        return result < 0 ? result : futex_requeue(&call);
    }
    case FUTEX_WAKE_OP: {
        int result = futex_address_check(address);
        return result < 0 ? result : futex_wake_operation(&call);
    }
    case FUTEX_LOCK_PI:
    case FUTEX_LOCK_PI2:
    case FUTEX_TRYLOCK_PI:
    case FUTEX_UNLOCK_PI:
    case FUTEX_WAIT_REQUEUE_PI:
    case FUTEX_CMP_REQUEUE_PI:
        kernel_lock_acquire();   /* the priority-inheritance state still lives under the kernel lock */
        return futex_priority_inheritance_command(&call);
    default:                 return -ENOSYS;
    }
}

/* ── futex_waitv (Linux 5.16): one thread waits on up to 128 words; see docs/kernel/linux-abi.md ("futex_waitv"). ── */

/* Linux futex_parse_waitv: only 32-bit words; NUMA and MPOL hints are accepted (one node). */
static int waitv_parse(futex_waiter_t *waiters, uint32_t *expected, uint64_t user_vector, uint32_t count) {
    for (uint32_t index = 0; index < count; index++) {
        struct futex_waitv entry;
        if (copy_from_user(&entry, user_vector + index * sizeof(entry), sizeof(entry)) < 0) return -EFAULT;
        if ((entry.flags & ~FUTEX2_VALID_MASK) || entry.reserved) return -EINVAL;
        if ((entry.flags & FUTEX2_SIZE_MASK) != FUTEX2_SIZE_U32 || (entry.value >> 32)) return -EINVAL;
        int result = futex_address_check(entry.address);
        if (result < 0) return result;
        futex_key_t key = word_key(entry.address, (entry.flags & FUTEX2_PRIVATE) != 0);
        if (!key.address) return -EFAULT;
        waiters[index] = (futex_waiter_t){ .key = key, .bitset = FUTEX_BITSET_MATCH_ANY, .thread = sched_current(),
                                           .user_address = entry.address };
        expected[index] = (uint32_t)entry.value;
    }
    return 0;
}

/* Index of a woken waiter after every waiter has left its bucket, or -1 (Linux futex_unqueue_multiple). */
static int waitv_unqueue(futex_waiter_t *waiters, uint32_t count) {
    int woken = -1;
    for (uint32_t index = 0; index < count; index++) {
        futex_waiter_unqueue(&waiters[index]);
        if (waiters[index].woken) woken = (int)index;
    }
    return woken;
}

#define WAITV_ALL_QUEUED INT32_MIN

/* Linux futex_wait_multiple_setup: queue each word, then check its value; a mismatch undoes the queueing. */
static int waitv_queue(futex_waiter_t *waiters, const uint32_t *expected, uint32_t count) {
    for (uint32_t index = 0; index < count; index++) {
        waiter_queue(&waiters[index]);
        uint32_t current;
        int fault = get_user(current, waiters[index].user_address);
        if (!fault && current == expected[index]) continue;
        int woken = waitv_unqueue(waiters, index + 1);
        if (woken >= 0) return woken;
        return fault ? -EFAULT : -EAGAIN;
    }
    return WAITV_ALL_QUEUED;
}

static int waitv_any_woken(const futex_waiter_t *waiters, uint32_t count) {
    for (uint32_t index = 0; index < count; index++) if (waiters[index].woken) return 1;
    return 0;
}

static int64_t waitv_sleep(futex_waiter_t *waiters, const uint32_t *expected, uint32_t count, uint64_t deadline) {
    int woken = waitv_queue(waiters, expected, count);
    if (woken != WAITV_ALL_QUEUED) return woken;
    int result = WAIT_WOKEN;
    while (result == WAIT_WOKEN && !waitv_any_woken(waiters, count)) result = linux_sleep_until(deadline);
    woken = waitv_unqueue(waiters, count);
    if (woken >= 0) return woken;
    return result == WAIT_TIMED_OUT ? -ETIMEDOUT : -ERESTARTSYS;
}

static int64_t sys_futex_waitv(uint64_t vector, uint64_t count, uint64_t flags, uint64_t timeout_address, int64_t clock) {
    if (flags || !count || count > FUTEX_WAITV_MAX || !vector) return -EINVAL;
    uint64_t deadline = 0;
    if (timeout_address) {
        if (clock != CLOCK_REALTIME && clock != CLOCK_MONOTONIC) return -EINVAL;
        struct timespec timeout;
        if (copy_from_user(&timeout, timeout_address, sizeof(timeout)) < 0) return -EFAULT;
        if (!linux_timespec_valid(&timeout)) return -EINVAL;
        deadline = linux_deadline_nanoseconds(&timeout, (int)clock, 1);
    }
    futex_waiter_t *waiters = kmalloc(count * (sizeof(futex_waiter_t) + sizeof(uint32_t)));
    if (!waiters) return -ENOMEM;
    uint32_t *expected = (uint32_t *)(waiters + count);
    int64_t result = waitv_parse(waiters, expected, vector, (uint32_t)count);
    if (result == 0) result = waitv_sleep(waiters, expected, (uint32_t)count, deadline);
    kfree(waiters);
    return result;
}

/* Linux handle_futex_death: a lock word still owned by the dying thread gets OWNER_DIED and wakes one waiter. */
static int robust_futex_release(uint64_t address, int32_t tid, int priority_inheritance, int pending) {
    uint32_t value;
    if ((address & (sizeof(uint32_t) - 1)) || get_user(value, address) < 0) return -EFAULT;
    if (pending && !priority_inheritance && !value) {
        futex_wake_address(address, 1);
        return 0;
    }
    while ((value & FUTEX_TID_MASK) == (uint32_t)tid) {
        uint32_t observed = value;
        if (user_compare_exchange_uint32(address, &observed, (value & FUTEX_WAITERS) | FUTEX_OWNER_DIED) < 0) return -EFAULT;
        if (observed == value) {
            if (!priority_inheritance && (value & FUTEX_WAITERS)) futex_wake_address(address, 1);
            return 0;
        }
        value = observed;
    }
    return 0;
}

/* An entry's low bit marks a priority-inheritance lock (Linux fetch_robust_entry). */
static int robust_entry_fetch(uint64_t user_address, uint64_t *entry, int *priority_inheritance) {
    uint64_t value;
    if (get_user(value, user_address) < 0) return -EFAULT;
    *entry = value & ~1ULL;
    *priority_inheritance = value & 1;
    return 0;
}

/* Linux exit_robust_list: runs at exit and exec while the thread's address space is still mapped. */
void futex_release_robust_list(linux_thread_t *thread, int32_t tid) {
    uint64_t head = thread->robust_list_head;
    thread->robust_list_head = 0;
    uint64_t entry, pending;
    int64_t futex_offset;
    int priority_inheritance, pending_priority_inheritance;
    if (!head || robust_entry_fetch(head, &entry, &priority_inheritance) < 0 ||
        get_user(futex_offset, head + sizeof(uint64_t)) < 0 ||
        robust_entry_fetch(head + 2 * sizeof(uint64_t), &pending, &pending_priority_inheritance) < 0) return;
    for (int limit = ROBUST_LIST_LIMIT; entry != head && limit > 0; limit--) {
        uint64_t next;
        int next_priority_inheritance;
        int fetched = robust_entry_fetch(entry, &next, &next_priority_inheritance);
        if (entry != pending && robust_futex_release(entry + (uint64_t)futex_offset, tid, priority_inheritance, 0) < 0) return;
        if (fetched < 0) return;
        entry = next;
        priority_inheritance = next_priority_inheritance;
    }
    if (pending) robust_futex_release(pending + (uint64_t)futex_offset, tid, pending_priority_inheritance, 1);
}

static int64_t sys_set_robust_list(uint64_t head, uint64_t length) {
    if (length != 3 * sizeof(uint64_t)) return -EINVAL;
    linux_current_thread()->robust_list_head = head;
    return 0;
}

static int64_t sys_get_robust_list(int64_t tid, uint64_t head_address, uint64_t length_address) {
    process_lock_acquire();
    linux_thread_t *thread = tid ? linux_thread_find((int32_t)tid) : linux_current_thread();
    uint64_t head = thread ? thread->robust_list_head : 0;
    process_lock_release();
    if (!thread) return -ESRCH;
    if (put_user((uint64_t)(3 * sizeof(uint64_t)), length_address) < 0) return -EFAULT;   /* Linux order: length, then head */
    return put_user(head, head_address);
}

void linux_register_futex_syscalls(syscall_fn_t *table) {
    SYSCALL(table, 202, sys_futex);
    SYSCALL(table, 273, sys_set_robust_list);
    SYSCALL(table, 274, sys_get_robust_list);
    SYSCALL(table, 449, sys_futex_waitv);
}
