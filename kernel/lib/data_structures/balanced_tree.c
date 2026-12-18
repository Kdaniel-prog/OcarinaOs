/* kernel/lib/data_structures/balanced_tree.c — recursive AVL insert and remove; the depth stays below 1.44 log2(n). */
#include "balanced_tree.h"

static int32_t node_height(const balanced_tree_node_t *node) {
    return node ? node->height : 0;
}

static void node_refresh(const balanced_tree_t *tree, balanced_tree_node_t *node) {
    int32_t left_height = node_height(node->left), right_height = node_height(node->right);
    node->height = 1 + (left_height > right_height ? left_height : right_height);
    if (tree->update) tree->update(node);
}

static balanced_tree_node_t *rotate_right(const balanced_tree_t *tree, balanced_tree_node_t *node) {
    balanced_tree_node_t *pivot = node->left;
    node->left = pivot->right;
    pivot->right = node;
    node_refresh(tree, node);
    node_refresh(tree, pivot);
    return pivot;
}

static balanced_tree_node_t *rotate_left(const balanced_tree_t *tree, balanced_tree_node_t *node) {
    balanced_tree_node_t *pivot = node->right;
    node->right = pivot->left;
    pivot->left = node;
    node_refresh(tree, node);
    node_refresh(tree, pivot);
    return pivot;
}

static balanced_tree_node_t *rebalance(const balanced_tree_t *tree, balanced_tree_node_t *node) {
    node_refresh(tree, node);
    int32_t balance = node_height(node->left) - node_height(node->right);
    if (balance > 1) {
        if (node_height(node->left->left) < node_height(node->left->right)) node->left = rotate_left(tree, node->left);
        return rotate_right(tree, node);
    }
    if (balance < -1) {
        if (node_height(node->right->right) < node_height(node->right->left)) node->right = rotate_right(tree, node->right);
        return rotate_left(tree, node);
    }
    return node;
}

static balanced_tree_node_t *insert_below(const balanced_tree_t *tree, balanced_tree_node_t *root, balanced_tree_node_t *node) {
    if (!root) {
        node->left = node->right = NULL;
        node_refresh(tree, node);
        return node;
    }
    if (tree->less(node, root)) root->left = insert_below(tree, root->left, node);
    else root->right = insert_below(tree, root->right, node);
    return rebalance(tree, root);
}

static balanced_tree_node_t *detach_minimum(const balanced_tree_t *tree, balanced_tree_node_t *root, balanced_tree_node_t **minimum) {
    if (!root->left) {
        *minimum = root;
        return root->right;
    }
    root->left = detach_minimum(tree, root->left, minimum);
    return rebalance(tree, root);
}

static balanced_tree_node_t *remove_below(const balanced_tree_t *tree, balanced_tree_node_t *root, balanced_tree_node_t *node) {
    if (!root) return NULL;
    if (root == node) {
        if (!node->right) return node->left;
        balanced_tree_node_t *successor;
        balanced_tree_node_t *right = detach_minimum(tree, node->right, &successor);
        successor->left = node->left;
        successor->right = right;
        return rebalance(tree, successor);
    }
    if (tree->less(node, root)) root->left = remove_below(tree, root->left, node);
    else root->right = remove_below(tree, root->right, node);
    return rebalance(tree, root);
}

void balanced_tree_insert(balanced_tree_t *tree, balanced_tree_node_t *node) {
    tree->root = insert_below(tree, tree->root, node);
}

void balanced_tree_remove(balanced_tree_t *tree, balanced_tree_node_t *node) {
    tree->root = remove_below(tree, tree->root, node);
}

balanced_tree_node_t *balanced_tree_first(const balanced_tree_t *tree) {
    balanced_tree_node_t *node = tree->root;
    while (node && node->left) node = node->left;
    return node;
}

static void update_below(const balanced_tree_t *tree, balanced_tree_node_t *root, const balanced_tree_node_t *node) {
    if (root != node) update_below(tree, tree->less(node, root) ? root->left : root->right, node);
    node_refresh(tree, root);
}

void balanced_tree_update_path(balanced_tree_t *tree, const balanced_tree_node_t *node) {
    update_below(tree, tree->root, node);
}

balanced_tree_node_t *balanced_tree_find(const balanced_tree_t *tree, const balanced_tree_node_t *key) {
    balanced_tree_node_t *node = tree->root;
    while (node) {
        if (tree->less(key, node)) node = node->left;
        else if (tree->less(node, key)) node = node->right;
        else return node;
    }
    return NULL;
}
