/* linux/atomic.h — atomic integers on GCC __atomic builtins (sequentially consistent). */
#pragma once
#include <linux/types.h>
#include <linux/compiler_types.h>
#include <asm/barrier.h>

#define ATOMIC_INIT(value)    { (value) }
#define ATOMIC64_INIT(value)  { (value) }
#define ATOMIC_LONG_INIT(value) ATOMIC64_INIT(value)

#define xchg(pointer, value) __atomic_exchange_n(pointer, value, __ATOMIC_SEQ_CST)
#define cmpxchg(pointer, old, new_value) ({ typeof(*(pointer)) __expected = (old); \
    __atomic_compare_exchange_n(pointer, &__expected, new_value, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); \
    __expected; })
#define try_cmpxchg(pointer, old_pointer, new_value) \
    __atomic_compare_exchange_n(pointer, old_pointer, new_value, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)

#define __linux_compatibility_atomic_operations(prefix, atomic_type, value_type) \
static inline value_type prefix##_read(const atomic_type *variable) { return READ_ONCE(variable->counter); } \
static inline void prefix##_set(atomic_type *variable, value_type value) { WRITE_ONCE(variable->counter, value); } \
static inline value_type prefix##_add_return(value_type value, atomic_type *variable) \
    { return __atomic_add_fetch(&variable->counter, value, __ATOMIC_SEQ_CST); } \
static inline value_type prefix##_sub_return(value_type value, atomic_type *variable) \
    { return __atomic_sub_fetch(&variable->counter, value, __ATOMIC_SEQ_CST); } \
static inline value_type prefix##_fetch_add(value_type value, atomic_type *variable) \
    { return __atomic_fetch_add(&variable->counter, value, __ATOMIC_SEQ_CST); } \
static inline value_type prefix##_fetch_sub(value_type value, atomic_type *variable) \
    { return __atomic_fetch_sub(&variable->counter, value, __ATOMIC_SEQ_CST); } \
static inline value_type prefix##_fetch_or(value_type value, atomic_type *variable) \
    { return __atomic_fetch_or(&variable->counter, value, __ATOMIC_SEQ_CST); } \
static inline value_type prefix##_fetch_and(value_type value, atomic_type *variable) \
    { return __atomic_fetch_and(&variable->counter, value, __ATOMIC_SEQ_CST); } \
static inline void prefix##_add(value_type value, atomic_type *variable) { prefix##_add_return(value, variable); } \
static inline void prefix##_sub(value_type value, atomic_type *variable) { prefix##_sub_return(value, variable); } \
static inline void prefix##_or(value_type value, atomic_type *variable) { prefix##_fetch_or(value, variable); } \
static inline void prefix##_and(value_type value, atomic_type *variable) { prefix##_fetch_and(value, variable); } \
static inline void prefix##_inc(atomic_type *variable) { prefix##_add(1, variable); } \
static inline void prefix##_dec(atomic_type *variable) { prefix##_sub(1, variable); } \
static inline value_type prefix##_inc_return(atomic_type *variable) { return prefix##_add_return(1, variable); } \
static inline value_type prefix##_dec_return(atomic_type *variable) { return prefix##_sub_return(1, variable); } \
static inline bool prefix##_dec_and_test(atomic_type *variable) { return prefix##_dec_return(variable) == 0; } \
static inline bool prefix##_inc_and_test(atomic_type *variable) { return prefix##_inc_return(variable) == 0; } \
static inline bool prefix##_sub_and_test(value_type value, atomic_type *variable) \
    { return prefix##_sub_return(value, variable) == 0; } \
static inline value_type prefix##_xchg(atomic_type *variable, value_type value) \
    { return xchg(&variable->counter, value); } \
static inline value_type prefix##_cmpxchg(atomic_type *variable, value_type old, value_type new_value) \
    { return cmpxchg(&variable->counter, old, new_value); } \
static inline bool prefix##_try_cmpxchg(atomic_type *variable, value_type *old, value_type new_value) \
    { return try_cmpxchg(&variable->counter, old, new_value); } \
static inline bool prefix##_add_unless(atomic_type *variable, value_type value, value_type unless) \
{ \
    value_type current_value = prefix##_read(variable); \
    do { \
        if (current_value == unless) \
            return false; \
    } while (!prefix##_try_cmpxchg(variable, &current_value, current_value + value)); \
    return true; \
} \
static inline bool prefix##_inc_not_zero(atomic_type *variable) { return prefix##_add_unless(variable, 1, 0); }

__linux_compatibility_atomic_operations(atomic, atomic_t, int)
__linux_compatibility_atomic_operations(atomic64, atomic64_t, s64)
__linux_compatibility_atomic_operations(atomic_long, atomic_long_t, s64)
