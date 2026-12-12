/* kernel/mm/heap.h — kernel heap with per-subsystem accounting (see docs/memory.md). */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include "memory_tag.h"

void  heap_init(void);
void *heap_allocate(size_t size, memory_tag_t tag);
#define kmalloc(size) heap_allocate((size), MEMORY_TAG)
void  kfree(void *pointer);

/* Bytes of live allocations charged to tag (requested sizes rounded to the heap alignment). */
uint64_t heap_tag_bytes(memory_tag_t tag);
/* Bytes the heap currently holds, used or free. */
uint64_t heap_capacity_bytes(void);
