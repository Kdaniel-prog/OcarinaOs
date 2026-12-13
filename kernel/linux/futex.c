#include "task.h"
#include "../../kernel/sched/sched.h"
#include <stddef.h>

/* Private memory is keyed by (address space, virtual address) since copy-on-write moves pages; see docs/linux-abi.md. */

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
#define NANOSECONDS_PER_SECOND 1000000000

static futex_waiter_t *waiters;

/* Key of a user word (address 0 = fault); reading it first lets the page-fault hook map it. */
static futex_key_t futex_key(uint64_t user_address) {
    address_space_t *space = linux_current_process()->address_space;
    uint32_t value;
    if (get_user(value, user_address) < 0) return (futex_key_t){ 0 };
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

/* Linux get_futex_key: a misaligned word is EINVAL, an address outside user space EFAULT. */
static int address_check(uint64_t address) {
    if (address & (sizeof(uint32_t) - 1)) return -EINVAL;
    return user_range_valid(address, sizeof(uint32_t)) ? 0 : -EFAULT;
}

static int futex_wait(uint64_t address, uint32_t expected, uint64_t deadline, int has_timeout, uint32_t bitset) {
    if (!bitset) return -EINVAL;
    futex_key_t key = futex_key(address);
    uint32_t current;
    if (!key.address || get_user(current, address) < 0) return -EFAULT;
    if (current != expected) return -EAGAIN;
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
    int checked = address_check(second_address);
    if (checked < 0) return checked;
    futex_key_t second_key = futex_key(second_address);
    futex_key_t key = futex_key(address);
    uint32_t old_value, new_value;
    if (!key.address || !second_key.address || get_user(old_value, second_address) < 0) return -EFAULT;
    switch (op) {
    case FUTEX_OP_SET:  new_value = argument; break;
    case FUTEX_OP_ADD:  new_value = old_value + argument; break;
    case FUTEX_OP_OR:   new_value = old_value | argument; break;
    case FUTEX_OP_ANDN: new_value = old_value & ~argument; break;
    case FUTEX_OP_XOR:  new_value = old_value ^ argument; break;
    default: return -ENOSYS;
    }
    if (put_user(new_value, second_address) < 0) return -EFAULT;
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
    uint32_t command = (uint32_t)operation & FUTEX_COMMAND_MASK;
    int clock = (operation & FUTEX_CLOCK_REALTIME) ? CLOCK_REALTIME : CLOCK_MONOTONIC;
    uint64_t deadline = 0;
    /* As in Linux sys_futex, the timeout is copied and checked before the futex word. */
    if (timeout_or_count && (command == FUTEX_WAIT || command == FUTEX_WAIT_BITSET)) {
        struct timespec timeout;
        if (copy_from_user(&timeout, timeout_or_count, sizeof(timeout)) < 0) return -EFAULT;
        if (timeout.tv_sec < 0 || timeout.tv_nsec < 0 || timeout.tv_nsec >= NANOSECONDS_PER_SECOND) return -EINVAL;
        /* FUTEX_WAIT takes a relative timeout, FUTEX_WAIT_BITSET an absolute one. */
        deadline = linux_deadline_from_timespec(&timeout, clock, command == FUTEX_WAIT_BITSET);
    }
    int checked = address_check(address);
    if (checked < 0) return checked;
    switch (command) {
    case FUTEX_WAIT:
    case FUTEX_WAIT_BITSET: {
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
        checked = address_check(second_address);
        if (checked < 0) return checked;
        futex_key_t key = futex_key(address), second_key = futex_key(second_address);
        if (!key.address || !second_key.address) return -EFAULT;
        uint32_t current;
        if (command == FUTEX_CMP_REQUEUE && get_user(current, address) < 0) return -EFAULT;
        if (command == FUTEX_CMP_REQUEUE && current != (uint32_t)third_value) return -EAGAIN;
        return futex_wake_key(key, (int)value, FUTEX_BITSET_MATCH_ANY, second_key, (int)timeout_or_count);
    }
    case FUTEX_WAKE_OP:
        return futex_wake_operation(address, second_address, (int)value, (int)timeout_or_count, (uint32_t)third_value);
    default:
        return -ENOSYS;
    }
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
    linux_thread_t *thread = tid ? linux_thread_find((int32_t)tid) : linux_current_thread();
    if (!thread) return -ESRCH;
    if (put_user((uint64_t)(3 * sizeof(uint64_t)), length_address) < 0) return -EFAULT;   /* Linux order: length, then head */
    return put_user(thread->robust_list_head, head_address);
}

void linux_register_futex_syscalls(syscall_fn_t *table) {
    SYSCALL(table, 202, sys_futex);
    SYSCALL(table, 273, sys_set_robust_list);
    SYSCALL(table, 274, sys_get_robust_list);
}
