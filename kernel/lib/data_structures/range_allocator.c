/* kernel/lib/data_structures/range_allocator.c — holes in an augmented AVL tree; allocation takes the front of the lowest hole that fits. */
#include "range_allocator.h"
#include "mm/heap/heap.h"

typedef struct {
    balanced_tree_node_t node;
    uint64_t start;
    uint64_t length;
    uint64_t largest;     /* largest hole length in this subtree */
} range_hole_t;

static range_hole_t *hole_of(const balanced_tree_node_t *node) {
    return node ? BALANCED_TREE_ENTRY(node, range_hole_t, node) : NULL;
}

static int hole_less(const balanced_tree_node_t *first, const balanced_tree_node_t *second) {
    return hole_of(first)->start < hole_of(second)->start;
}

static uint64_t largest_of(const balanced_tree_node_t *node) { return node ? hole_of(node)->largest : 0; }

static void hole_update(balanced_tree_node_t *node) {
    range_hole_t *hole = hole_of(node);
    uint64_t left = largest_of(node->left), right = largest_of(node->right);
    hole->largest = hole->length;
    if (left > hole->largest) hole->largest = left;
    if (right > hole->largest) hole->largest = right;
}

static int hole_insert(range_allocator_t *allocator, range_hole_t *hole, uint64_t start, uint64_t length) {
    if (!hole && !(hole = kmalloc(sizeof(range_hole_t)))) return 0;
    hole->start = start;
    hole->length = length;
    balanced_tree_insert(&allocator->holes, &hole->node);
    return 1;
}

int range_allocator_initialize(range_allocator_t *allocator, uint64_t start, uint64_t length) {
    allocator->holes.root = NULL;
    allocator->holes.less = hole_less;
    allocator->holes.update = hole_update;
    return hole_insert(allocator, NULL, start, length);
}

/* The lowest hole of at least length bytes: left subtree first, then the node, then the right subtree. */
static range_hole_t *first_fit(const range_allocator_t *allocator, uint64_t length) {
    const balanced_tree_node_t *node = allocator->holes.root;
    if (largest_of(node) < length) return NULL;
    for (;;) {
        if (largest_of(node->left) >= length) node = node->left;
        else if (hole_of(node)->length >= length) return hole_of(node);
        else node = node->right;
    }
}

int range_allocate(range_allocator_t *allocator, uint64_t length, uint64_t *start) {
    range_hole_t *hole = length ? first_fit(allocator, length) : NULL;
    if (!hole) return 0;
    *start = hole->start;
    balanced_tree_remove(&allocator->holes, &hole->node);
    if (hole->length == length) kfree(hole);
    else hole_insert(allocator, hole, hole->start + length, hole->length - length);
    return 1;
}

/* The hole that ends exactly at start, or that begins exactly at end; NULL when there is none. */
static range_hole_t *neighbour_find(const range_allocator_t *allocator, uint64_t start, uint64_t end) {
    const balanced_tree_node_t *node = allocator->holes.root;
    while (node) {
        range_hole_t *hole = hole_of(node);
        if (hole->start + hole->length == start || hole->start == end) return hole;
        node = hole->start < start ? node->right : node->left;
    }
    return NULL;
}

int range_free(range_allocator_t *allocator, uint64_t start, uint64_t length) {
    range_hole_t *reused = NULL;
    range_hole_t *neighbour;
    while ((neighbour = neighbour_find(allocator, start, start + length))) {
        balanced_tree_remove(&allocator->holes, &neighbour->node);
        if (neighbour->start < start) start = neighbour->start;
        length += neighbour->length;
        if (reused) kfree(reused);
        reused = neighbour;
    }
    return hole_insert(allocator, reused, start, length);
}
