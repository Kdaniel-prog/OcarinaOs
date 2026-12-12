/* linux/log2.h — integer base-2 logarithms and powers of two. */
#pragma once
#include <linux/types.h>

static inline bool is_power_of_2(unsigned long value)
{
    return value != 0 && (value & (value - 1)) == 0;
}

static inline int __ilog2_u64(u64 value)
{
    return 63 - __builtin_clzll(value);
}

#define ilog2(value)                   __ilog2_u64((u64)(value))
#define roundup_pow_of_two(value)      ((value) <= 1 ? 1UL : 1UL << (ilog2((value) - 1) + 1))
#define rounddown_pow_of_two(value)    (1UL << ilog2(value))
#define order_base_2(value)            ((value) <= 1 ? 0 : ilog2((value) - 1) + 1)
