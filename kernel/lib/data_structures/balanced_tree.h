/* kernel/lib/data_structures/balanced_tree.h — intrusive AVL tree with an optional augmentation callback (see docs/kernel/scheduler.md, docs/kernel/memory.md). */
#pragma once
#include <stdint.h>
#include <stddef.h>

typedef struct balanced_tree_node {
    struct balanced_tree_node *left;
    struct balanced_tree_node *right;
    int32_t height;
} balanced_tree_node_t;

typedef struct {
    balanced_tree_node_t *root;
    /* Strict total order: ties must be broken (for example by address) so every node has a unique place. */
    int  (*less)(const balanced_tree_node_t *first, const balanced_tree_node_t *second);
    /* Recomputes augmented data of node from its children; NULL when the tree carries none. */
    void (*update)(balanced_tree_node_t *node);
} balanced_tree_t;

#define BALANCED_TREE_ENTRY(node, type, member) ((type *)((char *)(node) - offsetof(type, member)))

/* O(log n); the node must not be in a tree. */
void balanced_tree_insert(balanced_tree_t *tree, balanced_tree_node_t *node);
/* O(log n); the node must be in this tree. */
void balanced_tree_remove(balanced_tree_t *tree, balanced_tree_node_t *node);
/* Smallest node or NULL, O(log n). */
balanced_tree_node_t *balanced_tree_first(const balanced_tree_t *tree);
/* Recomputes the augmentation from the root down to node after node's augmented data changed, O(log n). */
void balanced_tree_update_path(balanced_tree_t *tree, const balanced_tree_node_t *node);
/* The node ordered equal to key (neither less than the other) or NULL, O(log n). */
balanced_tree_node_t *balanced_tree_find(const balanced_tree_t *tree, const balanced_tree_node_t *key);
