/* linux/swab.h — byte swapping. */
#pragma once
#include <linux/types.h>

#define swab16(value) ((__u16)__builtin_bswap16((__u16)(value)))
#define swab32(value) ((__u32)__builtin_bswap32((__u32)(value)))
#define swab64(value) ((__u64)__builtin_bswap64((__u64)(value)))
