/* kernel/vfs/cache/node_hash.c — resizable chained hash of filesystem nodes, shared by ext4, FAT, exFAT and NTFS. */
#include "node_hash.h"
#include "lib/memory.h"
#include "mm/heap/heap.h"
#include <stddef.h>

#define MINIMUM_BUCKETS      64
#define GROW_LOAD            2      /* grow when count exceeds GROW_LOAD nodes per bucket */
#define SHRINK_LOAD_DIVISOR  8      /* shrink when fewer than one node per SHRINK_LOAD_DIVISOR buckets */
#define FIBONACCI_MULTIPLIER 0x9E3779B97F4A7C15ULL

/* Fibonacci hashing spreads sequential inode numbers over every bucket of a power-of-two table. */
static uint32_t bucket_of(uint64_t key, uint32_t bucket_count) {
    return (uint32_t)((key * FIBONACCI_MULTIPLIER) >> 32) & (bucket_count - 1);
}

static node_hash_link_t **buckets_allocate(uint32_t bucket_count) {
    node_hash_link_t **buckets = kmalloc(bucket_count * sizeof(node_hash_link_t *));
    if (buckets) memory_zero(buckets, bucket_count * sizeof(node_hash_link_t *));
    return buckets;
}

int node_hash_initialize(node_hash_t *hash) {
    hash->count = 0;
    hash->bucket_count = MINIMUM_BUCKETS;
    hash->buckets = buckets_allocate(MINIMUM_BUCKETS);
    return hash->buckets ? 0 : -1;
}

void node_hash_destroy(node_hash_t *hash) {
    kfree(hash->buckets);
    hash->buckets = NULL;
    hash->bucket_count = hash->count = 0;
}

/* Rehashes into bucket_count buckets; on allocation failure the old table stays (still correct, only slower). */
static void resize(node_hash_t *hash, uint32_t bucket_count) {
    node_hash_link_t **buckets = buckets_allocate(bucket_count);
    if (!buckets) return;
    for (uint32_t bucket = 0; bucket < hash->bucket_count; bucket++)
        for (node_hash_link_t *link = hash->buckets[bucket], *following; link; link = following) {
            following = link->next;
            node_hash_link_t **head = &buckets[bucket_of(link->key, bucket_count)];
            link->next = *head;
            *head = link;
        }
    kfree(hash->buckets);
    hash->buckets = buckets;
    hash->bucket_count = bucket_count;
}

node_hash_link_t *node_hash_find(const node_hash_t *hash, uint64_t key) {
    for (node_hash_link_t *link = hash->buckets[bucket_of(key, hash->bucket_count)]; link; link = link->next)
        if (link->key == key) return link;
    return NULL;
}

/* Resizing happens only here, so callers may remove nodes while they walk the buckets. */
void node_hash_insert(node_hash_t *hash, node_hash_link_t *link, uint64_t key) {
    if (hash->count >= hash->bucket_count * GROW_LOAD) resize(hash, hash->bucket_count * 2);
    else if (hash->bucket_count > MINIMUM_BUCKETS && hash->count < hash->bucket_count / SHRINK_LOAD_DIVISOR)
        resize(hash, hash->bucket_count / 2);
    node_hash_link_t **head = &hash->buckets[bucket_of(key, hash->bucket_count)];
    link->key = key;
    link->next = *head;
    *head = link;
    hash->count++;
}

void node_hash_remove(node_hash_t *hash, node_hash_link_t *link) {
    node_hash_link_t **cursor = &hash->buckets[bucket_of(link->key, hash->bucket_count)];
    while (*cursor && *cursor != link) cursor = &(*cursor)->next;
    if (!*cursor) return;
    *cursor = link->next;
    hash->count--;
}
