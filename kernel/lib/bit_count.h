#pragma once
#include <stdint.h>
/* Number of set bits: the CPU baseline has no POPCNT and the kernel links no libgcc. */

static inline uint32_t bit_count(uint64_t value) {
    value -= (value >> 1) & 0x5555555555555555ULL;
    value = (value & 0x3333333333333333ULL) + ((value >> 2) & 0x3333333333333333ULL);
    value = (value + (value >> 4)) & 0x0F0F0F0F0F0F0F0FULL;
    return (uint32_t)((value * 0x0101010101010101ULL) >> 56);
}
