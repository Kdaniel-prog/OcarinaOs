/* linux/bits.h — single-bit and mask helpers. */
#pragma once
#include <linux/const.h>

#define BITS_PER_BYTE       8
#define BITS_PER_LONG       64
#define BITS_PER_LONG_LONG  64
#define BIT(bit)            (1UL << (bit))
#define BIT_ULL(bit)        (1ULL << (bit))
#define BIT_MASK(bit)       (1UL << ((bit) % BITS_PER_LONG))
#define BIT_WORD(bit)       ((bit) / BITS_PER_LONG)
#define BITS_TO_LONGS(bits) (((bits) + BITS_PER_LONG - 1) / BITS_PER_LONG)
#define GENMASK(high, low)     (((~0UL) - (1UL << (low)) + 1) & (~0UL >> (BITS_PER_LONG - 1 - (high))))
#define GENMASK_ULL(high, low) (((~0ULL) - (1ULL << (low)) + 1) & (~0ULL >> (BITS_PER_LONG_LONG - 1 - (high))))
