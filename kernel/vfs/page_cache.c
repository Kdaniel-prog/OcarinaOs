/* kernel/vfs/page_cache.c — page cache for disk file contents: hash lookup, LRU reclaim (see docs/memory.md). */
#include "page_cache.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "mm/heap.h"
#include "cpu/spinlock.h"

#define PAGE_SIZE              4096ULL
#define HASH_BUCKETS           1024      /* power of two */
#define RECLAIM_BATCH          32
#define LOW_WATERMARK_DIVISOR  64        /* keep 1/64 of RAM free for allocators that cannot reclaim */
#define LOW_WATERMARK_MINIMUM  256

typedef struct cached_page {
    vnode_t            *vnode;
    uint64_t            page_index;
    uint64_t            physical;       /* the cache holds one reference */
    struct cached_page *hash_next;
    struct cached_page *newer;          /* LRU list */
    struct cached_page *older;
} cached_page_t;

static slab_cache_t   entry_cache = SLAB_CACHE(cached_page_t);
static cached_page_t *buckets[HASH_BUCKETS];
static cached_page_t *newest, *oldest;
static uint64_t       cached_count;
static spinlock_t     cache_lock = SPINLOCK_INITIALIZER;

static cached_page_t **bucket_of(const vnode_t *vnode, uint64_t page_index) {
    uint64_t key = ((uint64_t)(uintptr_t)vnode >> 6) * 0x9E3779B97F4A7C15ULL ^ page_index * 0xC2B2AE3D27D4EB4FULL;
    return &buckets[(key >> 32) & (HASH_BUCKETS - 1)];
}

static cached_page_t *lookup(const vnode_t *vnode, uint64_t page_index) {
    for (cached_page_t *entry = *bucket_of(vnode, page_index); entry; entry = entry->hash_next)
        if (entry->vnode == vnode && entry->page_index == page_index) return entry;
    return NULL;
}

static void lru_unlink(cached_page_t *entry) {
    if (entry->newer) entry->newer->older = entry->older;
    else newest = entry->older;
    if (entry->older) entry->older->newer = entry->newer;
    else oldest = entry->newer;
}

static void lru_push_newest(cached_page_t *entry) {
    entry->newer = NULL;
    entry->older = newest;
    if (newest) newest->newer = entry;
    else oldest = entry;
    newest = entry;
}

static void entry_insert(cached_page_t *entry) {
    cached_page_t **bucket = bucket_of(entry->vnode, entry->page_index);
    entry->hash_next = *bucket;
    *bucket = entry;
    lru_push_newest(entry);
    cached_count++;
}

static void entry_remove(cached_page_t *entry) {
    cached_page_t **link = bucket_of(entry->vnode, entry->page_index);
    while (*link != entry) link = &(*link)->hash_next;
    *link = entry->hash_next;
    lru_unlink(entry);
    cached_count--;
}

static void entry_free(cached_page_t *entry) {
    pmm_free((void *)(uintptr_t)entry->physical);
    kfree(entry);
}

/* Lookups touch the entry (LRU); the disk read runs without the lock, so a second reader may race and lose. */
uint64_t page_cache_read_page(vnode_t *vnode, uint64_t page_index) {
    uint64_t flags = spinlock_acquire_save(&cache_lock);
    cached_page_t *entry = lookup(vnode, page_index);
    if (entry) {
        pmm_page_reference(entry->physical);
        lru_unlink(entry);
        lru_push_newest(entry);
        uint64_t physical = entry->physical;
        spinlock_release_restore(&cache_lock, flags);
        return physical;
    }
    spinlock_release_restore(&cache_lock, flags);

    void *page = page_allocate_reclaiming(MEMORY_TAG_FILESYSTEM);
    cached_page_t *created = page ? slab_allocate(&entry_cache) : NULL;
    if (!created) {
        if (page) pmm_free(page);
        return 0;
    }
    *created = (cached_page_t){ .vnode = vnode, .page_index = page_index, .physical = (uint64_t)(uintptr_t)page };
    uint8_t *bytes = phys_to_virt(created->physical);
    int64_t read = vfs_read(vnode, bytes, page_index * PAGE_SIZE, PAGE_SIZE);
    if (read < 0) {
        entry_free(created);
        return 0;
    }
    for (uint64_t index = (uint64_t)read; index < PAGE_SIZE; index++) bytes[index] = 0;

    flags = spinlock_acquire_save(&cache_lock);
    entry = lookup(vnode, page_index);
    cached_page_t *loser = entry ? created : NULL;
    if (!entry) {
        entry = created;
        entry_insert(entry);
    }
    pmm_page_reference(entry->physical);
    uint64_t physical = entry->physical;
    spinlock_release_restore(&cache_lock, flags);
    if (loser) entry_free(loser);
    return physical;
}

void page_cache_invalidate(vnode_t *vnode, uint64_t offset, uint64_t length) {
    if (!length || !__atomic_load_n(&cached_count, __ATOMIC_RELAXED)) return;
    uint64_t last = offset + length - 1 < offset ? UINT64_MAX / PAGE_SIZE : (offset + length - 1) / PAGE_SIZE;
    for (uint64_t page_index = offset / PAGE_SIZE; page_index <= last; page_index++) {
        uint64_t flags = spinlock_acquire_save(&cache_lock);
        cached_page_t *entry = lookup(vnode, page_index);
        if (entry) entry_remove(entry);
        uint64_t remaining = cached_count;
        spinlock_release_restore(&cache_lock, flags);
        if (entry) entry_free(entry);
        if (!remaining) return;
    }
}

/* One pass from the oldest entry; pages a mapping still references (count > 1) stay. */
uint64_t page_cache_reclaim(uint64_t page_count) {
    cached_page_t *victims = NULL;
    uint64_t freed = 0;
    uint64_t flags = spinlock_acquire_save(&cache_lock);
    for (cached_page_t *entry = oldest, *newer; entry && freed < page_count; entry = newer) {
        newer = entry->newer;
        if (pmm_page_references(entry->physical) > 1) continue;
        entry_remove(entry);
        entry->hash_next = victims;
        victims = entry;
        freed++;
    }
    spinlock_release_restore(&cache_lock, flags);
    while (victims) {
        cached_page_t *next = victims->hash_next;
        entry_free(victims);
        victims = next;
    }
    return freed;
}

uint64_t page_cache_pages(void) { return __atomic_load_n(&cached_count, __ATOMIC_RELAXED); }

static uint64_t low_watermark(void) {
    uint64_t pages = pmm_total_pages() / LOW_WATERMARK_DIVISOR;
    return pages > LOW_WATERMARK_MINIMUM ? pages : LOW_WATERMARK_MINIMUM;
}

void *page_allocate_reclaiming(memory_tag_t tag) {
    if (page_cache_pages() && pmm_free_pages() < low_watermark()) page_cache_reclaim(RECLAIM_BATCH);
    void *page = pmm_allocate_page(tag);
    if (!page && page_cache_reclaim(RECLAIM_BATCH)) page = pmm_allocate_page(tag);
    return page;
}
