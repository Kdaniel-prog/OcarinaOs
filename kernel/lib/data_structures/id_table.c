/* kernel/lib/data_structures/id_table.c — radix tree of 64-slot nodes with a "full" bitmap per node to find the lowest free id. */
#include "id_table.h"
#include "mm/heap/heap.h"
#include <stddef.h>

#define SLOT_BITS     6
#define SLOT_COUNT    (1u << SLOT_BITS)
#define SLOT_MASK     (SLOT_COUNT - 1)
#define ALL_SLOTS     (~0ULL)
#define LEVELS_MAX    5       /* 64^5 = 2^30 ids, so first_id + index stays inside 32 bits */

struct id_table_node {
    void    *slots[SLOT_COUNT];   /* leaf: entries; inner node: children */
    uint64_t used;                /* leaf: id taken; inner node: child present */
    uint64_t full;                /* leaf: same as used; inner node: child has no free id left */
};

static uint64_t slot_bit(uint32_t slot) { return 1ULL << slot; }

static uint32_t slot_of(uint64_t index, uint32_t level) { return (uint32_t)(index >> (SLOT_BITS * level)) & SLOT_MASK; }

static uint64_t capacity_of(uint32_t levels) { return 1ULL << (SLOT_BITS * levels); }

static id_table_node_t *node_create(void) {
    id_table_node_t *node = kmalloc(sizeof(id_table_node_t));
    if (!node) return NULL;
    for (uint32_t slot = 0; slot < SLOT_COUNT; slot++) node->slots[slot] = NULL;
    node->used = node->full = 0;
    return node;
}

static void tree_free(id_table_node_t *node, uint32_t level) {
    if (!node) return;
    if (level > 0)
        for (uint32_t slot = 0; slot < SLOT_COUNT; slot++) tree_free(node->slots[slot], level - 1);
    kfree(node);
}

/* Adds levels on top until the root has a free slot. */
static int tree_grow(id_table_t *table) {
    if (!table->root) {
        if (!(table->root = node_create())) return 0;
        table->levels = 1;
    }
    while (table->root->full == ALL_SLOTS) {
        id_table_node_t *root = table->levels < LEVELS_MAX ? node_create() : NULL;
        if (!root) return 0;
        root->slots[0] = table->root;
        root->used = root->full = slot_bit(0);
        table->root = root;
        table->levels++;
    }
    return 1;
}

int id_table_allocate(id_table_t *table, void *entry, uint32_t *id) {
    if (!tree_grow(table)) return 0;
    id_table_node_t *path[LEVELS_MAX];
    uint64_t index = 0;
    id_table_node_t *node = table->root;
    for (uint32_t level = table->levels - 1; level > 0; level--) {
        uint32_t slot = (uint32_t)__builtin_ctzll(~node->full);
        if (!node->slots[slot] && !(node->slots[slot] = node_create())) return 0;
        node->used |= slot_bit(slot);
        path[level] = node;
        index |= (uint64_t)slot << (SLOT_BITS * level);
        node = node->slots[slot];
    }
    uint32_t slot = (uint32_t)__builtin_ctzll(~node->full);
    node->slots[slot] = entry;
    node->used |= slot_bit(slot);
    node->full |= slot_bit(slot);
    index |= slot;
    for (uint32_t level = 1; level < table->levels && node->full == ALL_SLOTS; level++) {
        path[level]->full |= slot_bit(slot_of(index, level));
        node = path[level];
    }
    table->count++;
    *id = (uint32_t)index + table->first_id;
    return 1;
}

/* The inner nodes above a leaf: nodes[level] for level 1..depth-1. */
typedef struct {
    id_table_node_t *nodes[LEVELS_MAX];
    uint32_t depth;
} node_path_t;

/* The leaf holding index, or NULL when no id of that leaf is in use. */
static id_table_node_t *leaf_find(const id_table_t *table, uint64_t index, node_path_t *path) {
    path->depth = 0;
    if (!table->root || index >= capacity_of(table->levels)) return NULL;
    id_table_node_t *node = table->root;
    for (uint32_t level = table->levels - 1; level > 0 && node; level--) {
        path->nodes[level] = node;
        node = node->slots[slot_of(index, level)];
    }
    if (node) path->depth = table->levels;
    return node;
}

void *id_table_find(const id_table_t *table, uint32_t id) {
    node_path_t path;
    id_table_node_t *leaf = id >= table->first_id ? leaf_find(table, id - table->first_id, &path) : NULL;
    return leaf ? leaf->slots[slot_of(id - table->first_id, 0)] : NULL;
}

void id_table_replace(id_table_t *table, uint32_t id, void *entry) {
    node_path_t path;
    id_table_node_t *leaf = id >= table->first_id ? leaf_find(table, id - table->first_id, &path) : NULL;
    uint32_t slot = slot_of(id - table->first_id, 0);
    if (leaf && (leaf->used & slot_bit(slot))) leaf->slots[slot] = entry;
}

/* Clears the "full" marks above the freed slot and frees nodes that became empty (never the root). */
static void path_release(const node_path_t *path, id_table_node_t *leaf, uint64_t index) {
    id_table_node_t *child = leaf;
    for (uint32_t level = 1; level < path->depth; level++) {
        id_table_node_t *parent = path->nodes[level];
        uint32_t slot = slot_of(index, level);
        parent->full &= ~slot_bit(slot);
        if (child->used == 0) {
            kfree(child);
            parent->slots[slot] = NULL;
            parent->used &= ~slot_bit(slot);
        }
        child = parent;
    }
}

void *id_table_remove(id_table_t *table, uint32_t id) {
    if (id < table->first_id) return NULL;
    uint64_t index = id - table->first_id;
    node_path_t path;
    id_table_node_t *leaf = leaf_find(table, index, &path);
    uint32_t slot = slot_of(index, 0);
    if (!leaf || !(leaf->used & slot_bit(slot))) return NULL;
    void *entry = leaf->slots[slot];
    leaf->slots[slot] = NULL;
    leaf->used &= ~slot_bit(slot);
    leaf->full &= ~slot_bit(slot);
    path_release(&path, leaf, index);
    if (--table->count == 0) {
        tree_free(table->root, table->levels - 1);
        table->root = NULL;
        table->levels = 0;
    }
    return entry;
}

/* Index the search starts at, and the index of the entry it found. */
typedef struct {
    uint64_t start;
    uint64_t found;
} next_search_t;

/* Depth-first search for the first non-NULL entry at an index >= start below node, whose first index is base. */
static void *node_next(const id_table_node_t *node, uint32_t level, uint64_t base, next_search_t *search) {
    uint32_t shift = SLOT_BITS * level;
    uint32_t first_slot = search->start > base ? (uint32_t)((search->start - base) >> shift) : 0;
    for (uint32_t slot = first_slot; slot < SLOT_COUNT; slot++) {
        if (!(node->used & slot_bit(slot))) continue;
        uint64_t slot_base = base + ((uint64_t)slot << shift);
        if (level == 0) {
            if (!node->slots[slot]) continue;
            search->found = slot_base;
            return node->slots[slot];
        }
        void *entry = node_next(node->slots[slot], level - 1, slot_base, search);
        if (entry) return entry;
    }
    return NULL;
}

void *id_table_next(const id_table_t *table, uint32_t *id) {
    next_search_t search = { *id > table->first_id ? *id - table->first_id : 0, 0 };
    if (!table->root || search.start >= capacity_of(table->levels)) return NULL;
    void *entry = node_next(table->root, table->levels - 1, 0, &search);
    if (entry) *id = (uint32_t)search.found + table->first_id;
    return entry;
}
