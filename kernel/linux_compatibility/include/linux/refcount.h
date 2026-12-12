/* linux/refcount.h — reference counters. */
#pragma once
#include <linux/atomic.h>

typedef struct refcount_struct {
    atomic_t refs;
} refcount_t;

#define REFCOUNT_INIT(value) { .refs = ATOMIC_INIT(value) }

static inline void refcount_set(refcount_t *reference, int value) { atomic_set(&reference->refs, value); }
static inline unsigned int refcount_read(const refcount_t *reference) { return atomic_read(&reference->refs); }
static inline void refcount_inc(refcount_t *reference) { atomic_inc(&reference->refs); }
static inline void refcount_add(int value, refcount_t *reference) { atomic_add(value, &reference->refs); }
static inline bool refcount_inc_not_zero(refcount_t *reference) { return atomic_inc_not_zero(&reference->refs); }
static inline bool refcount_dec_and_test(refcount_t *reference) { return atomic_dec_and_test(&reference->refs); }
static inline void refcount_dec(refcount_t *reference) { atomic_dec(&reference->refs); }
static inline bool refcount_sub_and_test(int value, refcount_t *reference)
{
    return atomic_sub_and_test(value, &reference->refs);
}
