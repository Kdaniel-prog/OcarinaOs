/* kernel/vfs/cache/node_hash.h — resizable hash of a filesystem's in-memory nodes by inode number (see docs/kernel/filesystems.md). */
#pragma once
#include <stdint.h>

typedef struct node_hash_link {
    struct node_hash_link *next;
    uint64_t               key;
} node_hash_link_t;

/* Chained buckets that double when crowded and halve when mostly empty (checked on insert), so lookups stay O(1). */
typedef struct node_hash {
    node_hash_link_t **buckets;
    uint32_t           bucket_count;
    uint32_t           count;
} node_hash_t;

int  node_hash_initialize(node_hash_t *hash);
void node_hash_destroy(node_hash_t *hash);
node_hash_link_t *node_hash_find(const node_hash_t *hash, uint64_t key);
void node_hash_insert(node_hash_t *hash, node_hash_link_t *link, uint64_t key);
void node_hash_remove(node_hash_t *hash, node_hash_link_t *link);
