/* kernel/mm/heap/heap.h — kernel heap: slab caches on top of the PMM, per-subsystem accounting (see docs/kernel/memory.md). */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include "memory_tag.h"
#include "hal/cpu/spinlock.h"

#define HEAP_ALIGNMENT       16u
#define HEAP_RED_ZONE_BYTES  (HEAP_DEBUG ? 16u : 0u)

/* A cache of equal-sized slots carved from single pages; define one with SLAB_CACHE(type) for a hot object type. */
typedef struct slab_cache {
    uint32_t     slot_size;
    uint16_t     objects_per_slab;   /* 0 until the first allocation lays out the slab */
    uint16_t     objects_offset;
    struct slab *partial;            /* slabs with at least one free slot */
    struct slab *empty;              /* one fully free slab kept back, so alloc/free pairs do not hit the PMM */
    spinlock_t   lock;
} slab_cache_t;

#define SLAB_CACHE(type) { .slot_size = (sizeof(type) + 2 * HEAP_RED_ZONE_BYTES + HEAP_ALIGNMENT - 1) & ~(HEAP_ALIGNMENT - 1) }

void  heap_init(void);
void *heap_allocate(size_t size, memory_tag_t tag);
#define kmalloc(size) heap_allocate((size), MEMORY_TAG)
/* One uninitialized object from cache; free it with kfree. */
void *slab_cache_allocate(slab_cache_t *cache, memory_tag_t tag);
#define slab_allocate(cache) slab_cache_allocate((cache), MEMORY_TAG)
void  kfree(void *pointer);

/* Bytes of live slab slots charged to tag; allocations above 2016 bytes are PMM pages charged to tag instead. */
uint64_t heap_tag_bytes(memory_tag_t tag);
/* Bytes of slab pages the heap currently holds, used or free slots. */
uint64_t heap_capacity_bytes(void);
