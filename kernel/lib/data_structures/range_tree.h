/* kernel/lib/data_structures/range_tree.h — disjoint address ranges in an AVL tree with the largest gap per subtree (see docs/kernel/memory.md). */
#pragma once
#include "balanced_tree.h"

typedef struct range_node {
    balanced_tree_node_t tree_node;
    struct range_node   *previous, *next;   /* address order */
    uint64_t             start, end;        /* [start, end) */
    uint64_t             guard_below;       /* bytes below start that a gap search never hands out (stack guard gap) */
    uint64_t             gap_below;         /* free bytes between the previous range (or the floor) and start - guard_below */
    uint64_t             largest_gap;       /* largest gap_below in this subtree */
} range_node_t;

typedef struct {
    balanced_tree_t tree;
    range_node_t   *first, *last;
    uint64_t        floor;                  /* the gap below the first range starts here */
} range_tree_t;

/* Free range search: the highest aligned [address, address + length) inside [lowest, highest). */
typedef struct {
    uint64_t length;
    uint64_t alignment;                     /* power of two */
    uint64_t lowest, highest;               /* lowest must be above 0: 0 means "no gap" */
} range_gap_request_t;

#define RANGE_ENTRY(node, type, member) ((type *)((char *)(node) - offsetof(type, member)))

void          range_tree_initialize(range_tree_t *tree, uint64_t floor);
/* O(log n); node->start and node->end are set and the range overlaps no other. */
void          range_tree_insert(range_tree_t *tree, range_node_t *node);
void          range_tree_remove(range_tree_t *tree, range_node_t *node);
/* Moves the bounds of node without passing a neighbour, O(log n). */
void          range_tree_resize(range_tree_t *tree, range_node_t *node, uint64_t start, uint64_t end);
/* The last range that starts at or below address, or NULL; O(log n). */
range_node_t *range_tree_at_or_below(const range_tree_t *tree, uint64_t address);
/* The range containing address, or NULL. */
range_node_t *range_tree_find(const range_tree_t *tree, uint64_t address);
/* The first range that ends above address, or NULL. */
range_node_t *range_tree_first_ending_above(const range_tree_t *tree, uint64_t address);
/* Start of the highest free range that fits, or 0; O(log n) when the alignment is the granularity of the ranges. */
uint64_t      range_tree_find_gap(const range_tree_t *tree, const range_gap_request_t *request);
