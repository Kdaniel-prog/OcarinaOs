#include "task.h"
#include "cpu/spinlock.h"
#include "../../kernel/sched/sched.h"
#include <stddef.h>

/* Waiters hang in hashed buckets keyed like Linux futex_hash; private words by (address space, address). See docs/linux-abi.md. */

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

typedef struct futex_bucket {
    spinlock_t      lock;
    futex_waiter_t *head, *tail;   /* FIFO: the longest waiter is woken first */
} futex_bucket_t;

/* The six futex(2) arguments, decoded once. */
typedef struct futex_call {
    uint64_t address;
    uint32_t command;
    uint32_t value;
    uint64_t timeout_or_count;     /* timeout pointer, or val2 for REQUEUE and WAKE_OP */
    uint64_t second_address;
    uint32_t third_value;          /* bitset, compare value or encoded operation */
    int      clock;
} futex_call_t;

static futex_bucket_t buckets[FUTEX_BUCKET_COUNT];

/* Key of a user word (address 0 = fault); touching it first lets the page-fault hook map it. */
static futex_key_t futex_key(uint64_t user_address) {
    address_space_t *space = linux_current_process()->address_space;
    (void)*(volatile uint32_t *)user_address;
    memory_region_t *region = address_space_find(space, user_address);
    if (!region) return (futex_key_t){ 0 };
    if (region->kind == REGION_ANONYMOUS || region->kind == REGION_FILE_PRIVATE)
        return (futex_key_t){ .space = space, .address = user_address };
    uint64_t *pte = vmm_get_pte(space->pagemap, user_address, 0);
    if (!pte || !(*pte & VMM_PRESENT)) return (futex_key_t){ 0 };
    return (futex_key_t){ .address = (*pte & VMM_ADDRESS_MASK) | (user_address & (USER_PAGE_SIZE - 1)) };
}

static int key_equal(futex_key_t first, futex_key_t second) {
    return first.space == second.space && first.address == second.address;
}

static futex_bucket_t *bucket_of(futex_key_t key) {
    uint64_t mixed = (key.address ^ ((uint64_t)key.space * FUTEX_HASH_MULTIPLIER)) * FUTEX_HASH_MULTIPLIER;
    return &buckets[mixed >> (64 - FUTEX_BUCKET_BITS)];
}

/* Linux get_futex_key: a misaligned word is EINVAL, one outside user space EFAULT. */
static int address_check(uint64_t address) {
    if (address & (FUTEX_WORD_SIZE - 1)) return -EINVAL;
    return user_range_valid(address, FUTEX_WORD_SIZE) ? 0 : -EFAULT;
}

static void bucket_append(futex_bucket_t *bucket, futex_waiter_t *waiter) {
    waiter->next = NULL;
    waiter->previous = bucket->tail;
    if (bucket->tail) bucket->tail->next = waiter; else bucket->head = waiter;
    bucket->tail = waiter;
    __atomic_store_n(&waiter->bucket, bucket, __ATOMIC_RELEASE);
}

static void bucket_remove(futex_bucket_t *bucket, futex_waiter_t *waiter) {
    if (waiter->previous) waiter->previous->next = waiter->next; else bucket->head = waiter->next;
    if (waiter->next) waiter->next->previous = waiter->previous; else bucket->tail = waiter->previous;
    __atomic_store_n(&waiter->bucket, NULL, __ATOMIC_RELEASE);
}

/* A requeue may move the waiter between buckets, so lock, re-check, retry (Linux futex_unqueue). */
static void waiter_unqueue(futex_waiter_t *waiter) {
    for (;;) {
        futex_bucket_t *bucket = __atomic_load_n(&waiter->bucket, __ATOMIC_ACQUIRE);
        if (!bucket) return;
        spinlock_acquire(&bucket->lock);
        int still_there = waiter->bucket == bucket;
        if (still_there) bucket_remove(bucket, waiter);
        spinlock_release(&bucket->lock);
        if (still_there) return;
    }
}

/* Called with the bucket locked: the waiter leaves the bucket before it can run again. */
static void waiter_wake(futex_bucket_t *bucket, futex_waiter_t *waiter) {
    bucket_remove(bucket, waiter);
    waiter->woken = 1;
    sched_wake(waiter->thread);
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

/* The word is read before the bucket lock (it may fault); the kernel lock keeps wakers out until the waiter is queued. */
static int futex_wait(uint64_t address, uint32_t expected, uint64_t deadline_tick, uint32_t bitset) {
    if (!bitset) return -EINVAL;
    futex_key_t key = futex_key(address);
    if (!key.address) return -EFAULT;
    if (*(volatile uint32_t *)address != expected) return -EAGAIN;
    futex_waiter_t *waiter = &linux_current_thread()->futex_waiter;
    *waiter = (futex_waiter_t){ .key = key, .bitset = bitset, .thread = sched_current() };
    futex_bucket_t *bucket = bucket_of(key);
    spinlock_acquire(&bucket->lock);
    bucket_append(bucket, waiter);
    spinlock_release(&bucket->lock);
    int result = linux_sleep(deadline_tick);
    waiter_unqueue(waiter);
    if (waiter->woken) return 0;
    if (result == WAIT_TIMED_OUT) return -ETIMEDOUT;
    if (result == WAIT_INTERRUPTED) return deadline_tick ? -EINTR : -ERESTARTSYS;
    return 0;
}

/* Linux futex_wake: wakes at least one matching waiter, even when count is 0 or negative. */
static int futex_wake_key(futex_key_t key, int count, uint32_t bitset) {
    futex_bucket_t *bucket = bucket_of(key);
    int woken = 0;
    spinlock_acquire(&bucket->lock);
    for (futex_waiter_t *waiter = bucket->head, *following; waiter && woken < (count > 0 ? count : 1); waiter = following) {
        following = waiter->next;
        if (!key_equal(waiter->key, key) || !(waiter->bitset & bitset)) continue;
        waiter_wake(bucket, waiter);
        woken++;
    }
    spinlock_release(&bucket->lock);
    return woken;
}

int futex_wake_address(uint64_t user_address, int count) {
    futex_key_t key = futex_key(user_address);
    return key.address ? futex_wake_key(key, count, FUTEX_BITSET_MATCH_ANY) : 0;
}

/* Linux futex_requeue: wake count waiters, move up to requeue_count more to the second key; returns both together. */
static int requeue_waiters(futex_key_t key, futex_key_t second_key, int count, int requeue_count) {
    futex_bucket_t *bucket = bucket_of(key), *second_bucket = bucket_of(second_key);
    int handled = 0;
    buckets_lock(bucket, second_bucket);
    for (futex_waiter_t *waiter = bucket->head, *following; waiter; waiter = following) {
        following = waiter->next;
        if (handled - count >= requeue_count) break;
        if (!key_equal(waiter->key, key)) continue;
        if (++handled <= count) { waiter_wake(bucket, waiter); continue; }
        bucket_remove(bucket, waiter);
        waiter->key = second_key;
        bucket_append(second_bucket, waiter);
    }
    buckets_unlock(bucket, second_bucket);
    return handled;
}

static int64_t futex_requeue(const futex_call_t *call) {
    int count = (int)call->value, requeue_count = (int)(uint32_t)call->timeout_or_count;
    if (count < 0 || requeue_count < 0) return -EINVAL;
    int result = address_check(call->second_address);
    if (result < 0) return result;
    futex_key_t key = futex_key(call->address), second_key = futex_key(call->second_address);
    if (!key.address || !second_key.address) return -EFAULT;
    if (call->command == FUTEX_CMP_REQUEUE && *(volatile uint32_t *)call->address != call->third_value) return -EAGAIN;
    return requeue_waiters(key, second_key, count, requeue_count);
}

static int32_t sign_extend_field(uint32_t field) {
    return (int32_t)(field << (32 - FUTEX_OP_FIELD_BITS)) >> (32 - FUTEX_OP_FIELD_BITS);
}

/* One locked instruction on the user word (xchg, lock xadd, or a lock cmpxchg loop); returns the old value. */
static int atomic_operation(volatile uint32_t *word, uint32_t operation, uint32_t argument, uint32_t *old_value) {
    switch (operation) {
    case FUTEX_OP_SET:  *old_value = __atomic_exchange_n(word, argument, __ATOMIC_SEQ_CST); return 0;
    case FUTEX_OP_ADD:  *old_value = __atomic_fetch_add(word, argument, __ATOMIC_SEQ_CST); return 0;
    case FUTEX_OP_OR:   *old_value = __atomic_fetch_or(word, argument, __ATOMIC_SEQ_CST); return 0;
    case FUTEX_OP_ANDN: *old_value = __atomic_fetch_and(word, ~argument, __ATOMIC_SEQ_CST); return 0;
    case FUTEX_OP_XOR:  *old_value = __atomic_fetch_xor(word, argument, __ATOMIC_SEQ_CST); return 0;
    default:            return -ENOSYS;
    }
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
    memory_region_t *region = address_space_find(linux_current_process()->address_space, address);
    if (!region || !(region->protection & PROT_WRITE)) return -EFAULT;
    uint32_t old_value;
    int result = atomic_operation((volatile uint32_t *)address, FUTEX_OP_OPERATION(encoded), (uint32_t)argument, &old_value);
    if (result < 0) return result;
    return comparison_holds(FUTEX_OP_COMPARISON(encoded), (int32_t)old_value,
                            sign_extend_field(FUTEX_OP_COMPARE_ARGUMENT(encoded)));
}

static int64_t futex_wake_operation(const futex_call_t *call) {
    int result = address_check(call->second_address);
    if (result < 0) return result;
    futex_key_t key = futex_key(call->address), second_key = futex_key(call->second_address);
    if (!key.address || !second_key.address) return -EFAULT;
    int condition = apply_encoded_operation(call->second_address, call->third_value);
    if (condition < 0) return condition;
    int woken = futex_wake_key(key, (int)call->value, FUTEX_BITSET_MATCH_ANY);
    if (condition) woken += futex_wake_key(second_key, (int)(uint32_t)call->timeout_or_count, FUTEX_BITSET_MATCH_ANY);
    return woken;
}

/* FUTEX_WAIT takes a relative timeout, FUTEX_WAIT_BITSET an absolute one; only the latter may use CLOCK_REALTIME. */
static int64_t futex_wait_command(const futex_call_t *call) {
    if (call->clock == CLOCK_REALTIME && call->command != FUTEX_WAIT_BITSET) return -ENOSYS;
    uint64_t deadline_tick = 0;
    if (call->timeout_or_count) {
        if (!user_range_valid(call->timeout_or_count, sizeof(struct timespec))) return -EFAULT;
        const struct timespec *timeout = (const struct timespec *)call->timeout_or_count;
        if (!linux_timespec_valid(timeout)) return -EINVAL;
        deadline_tick = linux_deadline_from_timespec(timeout, call->clock, call->command == FUTEX_WAIT_BITSET);
    }
    int result = address_check(call->address);
    if (result < 0) return result;
    uint32_t bitset = call->command == FUTEX_WAIT ? FUTEX_BITSET_MATCH_ANY : call->third_value;
    return futex_wait(call->address, call->value, deadline_tick, bitset);
}

static int64_t futex_wake_command(const futex_call_t *call) {
    uint32_t bitset = call->command == FUTEX_WAKE ? FUTEX_BITSET_MATCH_ANY : call->third_value;
    if (!bitset) return -EINVAL;
    int result = address_check(call->address);
    if (result < 0) return result;
    futex_key_t key = futex_key(call->address);
    return key.address ? futex_wake_key(key, (int)call->value, bitset) : -EFAULT;
}

static int64_t sys_futex(uint64_t address, uint64_t operation, uint64_t value,
                         uint64_t timeout_or_count, uint64_t second_address, uint64_t third_value) {
    futex_call_t call = {
        .address = address, .command = (uint32_t)operation & FUTEX_COMMAND_MASK, .value = (uint32_t)value,
        .timeout_or_count = timeout_or_count, .second_address = second_address, .third_value = (uint32_t)third_value,
        .clock = (operation & FUTEX_CLOCK_REALTIME) ? CLOCK_REALTIME : CLOCK_MONOTONIC,
    };
    switch (call.command) {
    case FUTEX_WAIT:
    case FUTEX_WAIT_BITSET:  return futex_wait_command(&call);
    case FUTEX_WAKE:
    case FUTEX_WAKE_BITSET:  return futex_wake_command(&call);
    case FUTEX_REQUEUE:
    case FUTEX_CMP_REQUEUE: {
        int result = address_check(address);
        return result < 0 ? result : futex_requeue(&call);
    }
    case FUTEX_WAKE_OP: {
        int result = address_check(address);
        return result < 0 ? result : futex_wake_operation(&call);
    }
    default:                 return -ENOSYS;
    }
}

static int64_t sys_set_robust_list(uint64_t head, uint64_t length) {
    if (length != 3 * sizeof(uint64_t)) return -EINVAL;
    linux_current_thread()->robust_list_head = head;
    return 0;
}

static int64_t sys_get_robust_list(int64_t tid, uint64_t head_address, uint64_t length_address) {
    linux_thread_t *thread = tid ? linux_thread_find((int32_t)tid) : linux_current_thread();
    if (!thread) return -ESRCH;
    if (!user_range_valid(head_address, sizeof(uint64_t)) || !user_range_valid(length_address, sizeof(uint64_t)))
        return -EFAULT;
    *(uint64_t *)head_address = thread->robust_list_head;
    *(uint64_t *)length_address = 3 * sizeof(uint64_t);
    return 0;
}

void linux_register_futex_syscalls(syscall_fn_t *table) {
    SYSCALL(table, 202, sys_futex);
    SYSCALL(table, 273, sys_set_robust_list);
    SYSCALL(table, 274, sys_get_robust_list);
}
