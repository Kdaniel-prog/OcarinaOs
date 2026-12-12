#include "task.h"
#include "../../kernel/sched/sched.h"
#include <stddef.h>

/* Keys: private memory by (address space, virtual address), because copy-on-write moves its pages; shared memory by
   physical address, so processes mapping the same page meet. */

#define FUTEX_COMMAND_MASK 0x7F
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

#define NO_KEY ((futex_key_t){ 0 })

static futex_waiter_t *waiters;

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

static int address_valid(uint64_t address) {
    return user_range_valid(address, sizeof(uint32_t)) && (address & 3) == 0;
}

static int futex_wait(uint64_t address, uint32_t expected, uint64_t deadline, int has_timeout, uint32_t bitset) {
    if (!bitset) return -EINVAL;
    futex_key_t key = futex_key(address);
    if (!key.address) return -EFAULT;
    if (*(volatile uint32_t *)address != expected) return -EAGAIN;
    futex_waiter_t *waiter = &linux_current_thread()->futex_waiter;
    *waiter = (futex_waiter_t){ .key = key, .bitset = bitset, .woken = 0, .thread = sched_current(), .next = waiters };
    waiters = waiter;
    int result = (has_timeout && !deadline) ? WAIT_TIMED_OUT : linux_sleep(deadline);
    futex_waiter_t **link = &waiters;
    while (*link && *link != waiter) link = &(*link)->next;
    if (*link) *link = waiter->next;
    if (waiter->woken) return 0;
    if (result == WAIT_TIMED_OUT) return -ETIMEDOUT;
    if (result == WAIT_INTERRUPTED) return has_timeout ? -EINTR : -ERESTARTSYS;
    return 0;
}

/* Wakes up to count waiters on key; with requeue_key, moves up to requeue_count more to it. */
static int futex_wake_key(futex_key_t key, int count, uint32_t bitset, futex_key_t requeue_key, int requeue_count) {
    int woken = 0, moved = 0;
    for (futex_waiter_t *waiter = waiters; waiter; waiter = waiter->next) {
        if (!key_equal(waiter->key, key) || waiter->woken || !(waiter->bitset & bitset)) continue;
        if (woken < count) {
            waiter->woken = 1;
            sched_wake(waiter->thread);
            woken++;
        } else if (requeue_key.address && moved < requeue_count) {
            waiter->key = requeue_key;
            moved++;
        }
    }
    return woken + moved;
}

int futex_wake_address(uint64_t user_address, int count) {
    futex_key_t key = futex_key(user_address);
    return key.address ? futex_wake_key(key, count, FUTEX_BITSET_MATCH_ANY, NO_KEY, 0) : 0;
}

static int futex_wake_operation(uint64_t address, uint64_t second_address, int count, int second_count, uint32_t operation) {
    uint32_t op      = (operation >> 28) & 7;
    uint32_t compare = (operation >> 24) & 15;
    uint32_t argument = (operation >> 12) & 0xFFF;
    uint32_t compare_argument = operation & 0xFFF;
    if ((operation >> 31) & 1) argument = 1U << argument;
    if (!address_valid(second_address)) return -EFAULT;
    futex_key_t second_key = futex_key(second_address);
    futex_key_t key = futex_key(address);
    if (!key.address || !second_key.address) return -EFAULT;
    volatile uint32_t *second_word = (volatile uint32_t *)second_address;
    uint32_t old_value = *second_word;
    switch (op) {
    case FUTEX_OP_SET:  *second_word = argument; break;
    case FUTEX_OP_ADD:  *second_word = old_value + argument; break;
    case FUTEX_OP_OR:   *second_word = old_value | argument; break;
    case FUTEX_OP_ANDN: *second_word = old_value & ~argument; break;
    case FUTEX_OP_XOR:  *second_word = old_value ^ argument; break;
    default: return -ENOSYS;
    }
    int woken = futex_wake_key(key, count, FUTEX_BITSET_MATCH_ANY, NO_KEY, 0);
    int condition;
    switch (compare) {
    case FUTEX_OP_CMP_EQ: condition = old_value == compare_argument; break;
    case FUTEX_OP_CMP_NE: condition = old_value != compare_argument; break;
    case FUTEX_OP_CMP_LT: condition = (int32_t)old_value <  (int32_t)compare_argument; break;
    case FUTEX_OP_CMP_LE: condition = (int32_t)old_value <= (int32_t)compare_argument; break;
    case FUTEX_OP_CMP_GT: condition = (int32_t)old_value >  (int32_t)compare_argument; break;
    case FUTEX_OP_CMP_GE: condition = (int32_t)old_value >= (int32_t)compare_argument; break;
    default: return -ENOSYS;
    }
    if (condition) woken += futex_wake_key(second_key, second_count, FUTEX_BITSET_MATCH_ANY, NO_KEY, 0);
    return woken;
}

static int64_t sys_futex(uint64_t address, uint64_t operation, uint64_t value,
                         uint64_t timeout_or_count, uint64_t second_address, uint64_t third_value) {
    if (!address_valid(address)) return -EFAULT;
    uint32_t command = (uint32_t)operation & FUTEX_COMMAND_MASK;
    int clock = (operation & FUTEX_CLOCK_REALTIME) ? CLOCK_REALTIME : CLOCK_MONOTONIC;
    switch (command) {
    case FUTEX_WAIT:
    case FUTEX_WAIT_BITSET: {
        uint64_t deadline = 0;
        if (timeout_or_count) {
            if (!user_range_valid(timeout_or_count, sizeof(struct timespec))) return -EFAULT;
            /* FUTEX_WAIT takes a relative timeout, FUTEX_WAIT_BITSET an absolute one. */
            deadline = linux_deadline_from_timespec((const struct timespec *)timeout_or_count, clock,
                                                    command == FUTEX_WAIT_BITSET);
        }
        uint32_t bitset = command == FUTEX_WAIT ? FUTEX_BITSET_MATCH_ANY : (uint32_t)third_value;
        return futex_wait(address, (uint32_t)value, deadline, timeout_or_count != 0, bitset);
    }
    case FUTEX_WAKE:
    case FUTEX_WAKE_BITSET: {
        uint32_t bitset = command == FUTEX_WAKE ? FUTEX_BITSET_MATCH_ANY : (uint32_t)third_value;
        if (!bitset) return -EINVAL;
        futex_key_t key = futex_key(address);
        return key.address ? futex_wake_key(key, (int)value, bitset, NO_KEY, 0) : -EFAULT;
    }
    case FUTEX_REQUEUE:
    case FUTEX_CMP_REQUEUE: {
        if (!address_valid(second_address)) return -EFAULT;
        if (command == FUTEX_CMP_REQUEUE && *(volatile uint32_t *)address != (uint32_t)third_value) return -EAGAIN;
        futex_key_t key = futex_key(address), second_key = futex_key(second_address);
        if (!key.address || !second_key.address) return -EFAULT;
        return futex_wake_key(key, (int)value, FUTEX_BITSET_MATCH_ANY, second_key, (int)timeout_or_count);
    }
    case FUTEX_WAKE_OP:
        return futex_wake_operation(address, second_address, (int)value, (int)timeout_or_count, (uint32_t)third_value);
    default:
        return -ENOSYS;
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
