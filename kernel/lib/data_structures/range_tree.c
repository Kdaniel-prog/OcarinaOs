/* kernel/lib/data_structures/range_tree.c — address ranges ordered by start; each subtree knows its largest free gap (see docs/kernel/memory.md). */
#include "range_tree.h"

static range_node_t *range_of(const balanced_tree_node_t *node) {
    return node ? BALANCED_TREE_ENTRY(node, range_node_t, tree_node) : NULL;
}

static int start_less(const balanced_tree_node_t *first, const balanced_tree_node_t *second) {
    return range_of(first)->start < range_of(second)->start;
}

static void largest_gap_update(balanced_tree_node_t *tree_node) {
    range_node_t *node = range_of(tree_node);
    uint64_t largest = node->gap_below;
    if (tree_node->left && range_of(tree_node->left)->largest_gap > largest) largest = range_of(tree_node->left)->largest_gap;
    if (tree_node->right && range_of(tree_node->right)->largest_gap > largest) largest = range_of(tree_node->right)->largest_gap;
    node->largest_gap = largest;
}

void range_tree_initialize(range_tree_t *tree, uint64_t floor) {
    *tree = (range_tree_t){ .tree = { .root = NULL, .less = start_less, .update = largest_gap_update }, .floor = floor };
}

static uint64_t previous_end(const range_tree_t *tree, const range_node_t *node) {
    return node->previous ? node->previous->end : tree->floor;
}

/* The usable free bytes below node: its guard is never part of a gap. */
static uint64_t gap_of(const range_tree_t *tree, const range_node_t *node) {
    uint64_t free_bytes = node->start - previous_end(tree, node);
    return free_bytes > node->guard_below ? free_bytes - node->guard_below : 0;
}

/* Recomputes the gap below node (NULL: nothing to do) and the largest gaps on its path. */
static void gap_refresh(range_tree_t *tree, range_node_t *node) {
    if (!node) return;
    node->gap_below = gap_of(tree, node);
    balanced_tree_update_path(&tree->tree, &node->tree_node);
}

range_node_t *range_tree_at_or_below(const range_tree_t *tree, uint64_t address) {
    range_node_t *found = NULL;
    for (balanced_tree_node_t *cursor = tree->tree.root; cursor; ) {
        range_node_t *node = range_of(cursor);
        if (node->start <= address) {
            found = node;
            cursor = cursor->right;
        } else {
            cursor = cursor->left;
        }
    }
    return found;
}

range_node_t *range_tree_find(const range_tree_t *tree, uint64_t address) {
    range_node_t *node = range_tree_at_or_below(tree, address);
    return node && address < node->end ? node : NULL;
}

range_node_t *range_tree_first_ending_above(const range_tree_t *tree, uint64_t address) {
    range_node_t *node = range_tree_at_or_below(tree, address);
    if (!node) return tree->first;
    return address < node->end ? node : node->next;
}

void range_tree_insert(range_tree_t *tree, range_node_t *node) {
    range_node_t *previous = range_tree_at_or_below(tree, node->start);
    range_node_t *next = previous ? previous->next : tree->first;
    node->previous = previous;
    node->next = next;
    if (previous) previous->next = node; else tree->first = node;
    if (next) next->previous = node; else tree->last = node;
    node->gap_below = gap_of(tree, node);
    balanced_tree_insert(&tree->tree, &node->tree_node);
    gap_refresh(tree, next);
}

void range_tree_remove(range_tree_t *tree, range_node_t *node) {
    range_node_t *next = node->next;
    if (node->previous) node->previous->next = next; else tree->first = next;
    if (next) next->previous = node->previous; else tree->last = node->previous;
    balanced_tree_remove(&tree->tree, &node->tree_node);
    gap_refresh(tree, next);
}

void range_tree_resize(range_tree_t *tree, range_node_t *node, uint64_t start, uint64_t end) {
    node->start = start;
    node->end = end;
    gap_refresh(tree, node);
    gap_refresh(tree, node->next);
}

static uint64_t gap_candidate(const range_gap_request_t *request, uint64_t gap_start, uint64_t gap_end) {
    if (gap_start < request->lowest) gap_start = request->lowest;
    if (gap_end > request->highest) gap_end = request->highest;
    if (gap_end <= gap_start || gap_end - gap_start < request->length) return 0;
    uint64_t candidate = (gap_end - request->length) & ~(request->alignment - 1);
    return candidate >= gap_start ? candidate : 0;
}

/* Right subtree first (higher gaps); a subtree whose largest gap is too small is skipped whole. */
static uint64_t gap_search(const range_tree_t *tree, const balanced_tree_node_t *tree_node, const range_gap_request_t *request) {
    const range_node_t *node = range_of(tree_node);
    if (!node || node->largest_gap < request->length) return 0;
    uint64_t found = 0;
    if (node->end < request->highest) found = gap_search(tree, tree_node->right, request);
    if (!found && node->start - previous_end(tree, node) > node->guard_below)
        found = gap_candidate(request, previous_end(tree, node), node->start - node->guard_below);
    if (!found && node->start > request->lowest) found = gap_search(tree, tree_node->left, request);
    return found;
}

uint64_t range_tree_find_gap(const range_tree_t *tree, const range_gap_request_t *request) {
    uint64_t found = gap_candidate(request, tree->last ? tree->last->end : tree->floor, request->highest);
    return found ? found : gap_search(tree, tree->tree.root, request);
}
