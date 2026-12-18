/* kernel/lib/data_structures/range_allocator.h — first-fit allocator of address ranges over a balanced tree of holes, like Linux drm_mm. */
#pragma once
#include <stdint.h>
#include "balanced_tree.h"

/* Holes ordered by start, each subtree knowing its largest hole: allocate and free take O(log n) for n holes. */
typedef struct {
    balanced_tree_t holes;
} range_allocator_t;

/* Starts with one hole covering [start, start + length); 0 when memory is short. */
int  range_allocator_initialize(range_allocator_t *allocator, uint64_t start, uint64_t length);
/* The lowest range of length bytes: 1 with *start set, 0 when no hole is large enough. */
int  range_allocate(range_allocator_t *allocator, uint64_t length, uint64_t *start);
/* Gives back a range from range_allocate, merged with the holes next to it; 0 (range lost) when memory is short. */
int  range_free(range_allocator_t *allocator, uint64_t start, uint64_t length);
