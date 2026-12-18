#pragma once
#include "compatibility/linux/process/task.h"
#include "hal/cpu/spinlock.h"
/* Futex internals shared by futex.c and futex_priority_inheritance.c; see docs/kernel/linux-abi.md ("Futexes"). */

typedef struct futex_bucket {
    spinlock_t      lock;
    futex_waiter_t *head, *tail;   /* FIFO: the longest waiter is woken first */
    struct futex_pi_state *pi_states;   /* contended priority-inheritance words hashed here */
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
    int      private_word;         /* FUTEX_PRIVATE_FLAG: keyed by address space and address, with no lookup */
} futex_call_t;

/* A contended priority-inheritance word (Linux futex_pi_state): who owns it and how many wait for it. */
typedef struct futex_pi_state {
    futex_key_t            key;
    linux_thread_t        *owner;
    struct futex_pi_state *owner_previous, *owner_next;     /* the owner's pi_states list */
    struct futex_pi_state *bucket_previous, *bucket_next;
    uint32_t               waiter_count;
    int                    owner_fix_pending;                /* handed over at exit: the new owner still writes its TID */
} futex_pi_state_t;

/* Key of a user word; address 0 means the word could not be read. */
futex_key_t     futex_key_lookup(uint64_t user_address);
int             futex_key_equal(futex_key_t first, futex_key_t second);
futex_bucket_t *futex_bucket_of(futex_key_t key);
/* Linux get_futex_key checks: EINVAL for a misaligned word, EFAULT outside user space. */
int             futex_address_check(uint64_t address);
/* Called with the bucket locked. */
void            futex_bucket_append(futex_bucket_t *bucket, futex_waiter_t *waiter);
void            futex_bucket_remove(futex_bucket_t *bucket, futex_waiter_t *waiter);
/* Takes the waiter out of whatever bucket it is in now (a requeue may have moved it). */
void            futex_waiter_unqueue(futex_waiter_t *waiter);
/* LOCK_PI, LOCK_PI2, TRYLOCK_PI, UNLOCK_PI, WAIT_REQUEUE_PI and CMP_REQUEUE_PI (futex_priority_inheritance.c). */
int64_t         futex_priority_inheritance_command(const futex_call_t *call);
