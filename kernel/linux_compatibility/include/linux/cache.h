/* linux/cache.h — x86_64 cache line size. */
#pragma once

#define L1_CACHE_SHIFT   6
#define L1_CACHE_BYTES   (1 << L1_CACHE_SHIFT)
#define SMP_CACHE_BYTES  L1_CACHE_BYTES
