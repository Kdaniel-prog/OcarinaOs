/* kernel/vfs/page_cache.c — page cache for disk file contents: hash lookup, LRU reclaim (see docs/memory.md). */
#include "page_cache.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "mm/heap.h"
#include "cpu/spinlock.h"

#define PAGE_SIZE              4096ULL
#define BUCKETS_MINIMUM        1024      /* power of two */
#define BUCKETS_MAXIMUM        65536
#define PAGES_PER_BUCKET       16        /* sized from RAM: about one bucket per 16 pages */
#define RECLAIM_BATCH          32
#define LOW_WATERMARK_DIVISOR  64        /* keep 1/64 of RAM free for allocators that cannot reclaim */
#define LOW_WATERMARK_MINIMUM  256
#define WRITE_BACK_BATCH       16

typedef struct cached_page {
    vnode_t            *vnode;
    uint64_t            page_index;
    uint64_t            physical;       /* the cache holds one reference */
    uint8_t             shared;         /* handed to a MAP_SHARED mapping: newer than the disk until written back */
    uint8_t             dirty;          /* a mapping wrote it (PTE dirty bit seen); on the dirty list */
    struct cached_page *hash_next;
    struct cached_page *newer;          /* LRU list */
    struct cached_page *older;
    struct cached_page *dirty_next;
    struct cached_page *dirty_previous;
    struct cached_page *vnode_next;     /* the vnode's own list, so invalidation visits only its pages */
    struct cached_page *vnode_previous;
} cached_page_t;

typedef struct dirty_page {
    vnode_t  *vnode;                    /* referenced */
    uint64_t  page_index;
    uint64_t  physical;                 /* referenced */
} dirty_page_t;

static slab_cache_t   entry_cache = SLAB_CACHE(cached_page_t);
static cached_page_t **buckets;         /* allocated with the first cached page */
static uint64_t        bucket_mask;
static cached_page_t *newest, *oldest;
static cached_page_t *dirty_list;
static uint64_t       cached_count;
static uint64_t       shared_count;
static uint64_t       dirty_count;
static spinlock_t     cache_lock = SPINLOCK_INITIALIZER;

static cached_page_t **bucket_of(const vnode_t *vnode, uint64_t page_index) {
    uint64_t key = ((uint64_t)(uintptr_t)vnode >> 6) * 0x9E3779B97F4A7C15ULL ^ page_index * 0xC2B2AE3D27D4EB4FULL;
    return &buckets[(key >> 32) & bucket_mask];
}

static cached_page_t *lookup(const vnode_t *vnode, uint64_t page_index) {
    if (!buckets) return NULL;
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

static int buckets_allocate(void) {
    uint64_t count = BUCKETS_MINIMUM;
    while (count < BUCKETS_MAXIMUM && count * PAGES_PER_BUCKET < pmm_total_pages()) count *= 2;
    cached_page_t **table = kmalloc(count * sizeof(cached_page_t *));
    if (!table) return -1;
    for (uint64_t index = 0; index < count; index++) table[index] = NULL;
    uint64_t flags = spinlock_acquire_save(&cache_lock);
    int lost_race = buckets != NULL;
    if (!lost_race) { buckets = table; bucket_mask = count - 1; }
    spinlock_release_restore(&cache_lock, flags);
    if (lost_race) kfree(table);
    return 0;
}

static void entry_insert(cached_page_t *entry) {
    cached_page_t **bucket = bucket_of(entry->vnode, entry->page_index);
    entry->hash_next = *bucket;
    *bucket = entry;
    entry->vnode_previous = NULL;
    entry->vnode_next = entry->vnode->cached_pages;
    if (entry->vnode_next) entry->vnode_next->vnode_previous = entry;
    entry->vnode->cached_pages = entry;
    lru_push_newest(entry);
    cached_count++;
}

static void dirty_link(cached_page_t *entry) {
    entry->dirty = 1;
    entry->dirty_previous = NULL;
    entry->dirty_next = dirty_list;
    if (dirty_list) dirty_list->dirty_previous = entry;
    dirty_list = entry;
    dirty_count++;
}

static void dirty_unlink(cached_page_t *entry) {
    if (entry->dirty_previous) entry->dirty_previous->dirty_next = entry->dirty_next;
    else dirty_list = entry->dirty_next;
    if (entry->dirty_next) entry->dirty_next->dirty_previous = entry->dirty_previous;
    entry->dirty = 0;
    dirty_count--;
}

static void entry_remove(cached_page_t *entry) {
    cached_page_t **link = bucket_of(entry->vnode, entry->page_index);
    while (*link != entry) link = &(*link)->hash_next;
    *link = entry->hash_next;
    if (entry->vnode_previous) entry->vnode_previous->vnode_next = entry->vnode_next;
    else entry->vnode->cached_pages = entry->vnode_next;
    if (entry->vnode_next) entry->vnode_next->vnode_previous = entry->vnode_previous;
    lru_unlink(entry);
    cached_count--;
    if (entry->shared) shared_count--;
    if (entry->dirty) dirty_unlink(entry);
}

static void entry_free(cached_page_t *entry) {
    pmm_free((void *)(uintptr_t)entry->physical);
    kfree(entry);
}

static void entry_mark_shared(cached_page_t *entry, int shared) {
    if (!shared || entry->shared) return;
    entry->shared = 1;
    shared_count++;
}

/* Lookups touch the entry (LRU); the disk read runs without the lock, so a second reader may race and lose. */
static uint64_t cached_page(vnode_t *vnode, uint64_t page_index, int shared) {
    if (!buckets && buckets_allocate() < 0) return 0;
    uint64_t flags = spinlock_acquire_save(&cache_lock);
    cached_page_t *entry = lookup(vnode, page_index);
    if (entry) {
        pmm_page_reference(entry->physical);
        lru_unlink(entry);
        lru_push_newest(entry);
        entry_mark_shared(entry, shared);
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
    entry_mark_shared(entry, shared);
    pmm_page_reference(entry->physical);
    uint64_t physical = entry->physical;
    spinlock_release_restore(&cache_lock, flags);
    if (loser) entry_free(loser);
    return physical;
}

uint64_t page_cache_read_page(vnode_t *vnode, uint64_t page_index)   { return cached_page(vnode, page_index, 0); }
uint64_t page_cache_shared_page(vnode_t *vnode, uint64_t page_index) { return cached_page(vnode, page_index, 1); }

/* Copies between buffer and the cached pages of a range, outside the lock; shared_only skips pages no mapping changed. */
typedef struct range_copy {
    vnode_t  *vnode;
    uint64_t  offset;
    uint8_t  *buffer;
    uint64_t  length;
} range_copy_t;

static void cached_range_visit(const range_copy_t *range, int shared_only, int to_cache) {
    vnode_t *vnode = range->vnode;
    uint8_t *buffer = range->buffer;
    uint64_t length = range->length;
    for (uint64_t done = 0; done < length; ) {
        uint64_t position = range->offset + done, in_page = position % PAGE_SIZE;
        uint64_t chunk = PAGE_SIZE - in_page < length - done ? PAGE_SIZE - in_page : length - done;
        uint64_t flags = spinlock_acquire_save(&cache_lock);
        cached_page_t *entry = lookup(vnode, position / PAGE_SIZE);
        uint64_t physical = entry && (entry->shared || !shared_only) ? entry->physical : 0;
        if (physical) pmm_page_reference(physical);
        spinlock_release_restore(&cache_lock, flags);
        if (physical) {
            uint8_t *page = (uint8_t *)phys_to_virt(physical) + in_page;
            for (uint64_t index = 0; index < chunk; index++) {
                if (to_cache) page[index] = buffer[done + index];
                else buffer[done + index] = page[index];
            }
            pmm_free((void *)(uintptr_t)physical);
        }
        done += chunk;
    }
}

void page_cache_write_through(vnode_t *vnode, uint64_t offset, const void *buffer, uint64_t length) {
    range_copy_t range = { vnode, offset, (uint8_t *)buffer, length };
    if (__atomic_load_n(&cached_count, __ATOMIC_RELAXED)) cached_range_visit(&range, 0, 1);
}

void page_cache_read_shared(vnode_t *vnode, uint64_t offset, void *buffer, uint64_t length) {
    range_copy_t range = { vnode, offset, buffer, length };
    if (__atomic_load_n(&shared_count, __ATOMIC_RELAXED)) cached_range_visit(&range, 1, 0);
}

void page_cache_mark_dirty(vnode_t *vnode, uint64_t page_index) {
    uint64_t flags = spinlock_acquire_save(&cache_lock);
    cached_page_t *entry = lookup(vnode, page_index);
    if (entry && !entry->dirty) dirty_link(entry);
    spinlock_release_restore(&cache_lock, flags);
}

/* Moves up to WRITE_BACK_BATCH dirty pages of vnode (of any vnode when NULL) off the dirty list. */
static uint64_t dirty_pages_take(vnode_t *vnode, dirty_page_t *pages) {
    uint64_t taken = 0;
    uint64_t flags = spinlock_acquire_save(&cache_lock);
    for (cached_page_t *entry = dirty_list, *next; entry && taken < WRITE_BACK_BATCH; entry = next) {
        next = entry->dirty_next;
        if (vnode && entry->vnode != vnode) continue;
        dirty_unlink(entry);
        vnode_retain(entry->vnode);
        pmm_page_reference(entry->physical);
        pages[taken++] = (dirty_page_t){ entry->vnode, entry->page_index, entry->physical };
    }
    spinlock_release_restore(&cache_lock, flags);
    return taken;
}

/* Writes one page, never past the end of the file; like Linux, a failed page is reported once and not retried. */
static int dirty_page_write(const dirty_page_t *page) {
    uint64_t position = page->page_index * PAGE_SIZE, size = page->vnode->size;
    int64_t result = 0;
    if (position < size)
        result = page->vnode->ops->write(page->vnode, phys_to_virt(page->physical), position,
                                         size - position < PAGE_SIZE ? size - position : PAGE_SIZE);
    pmm_free((void *)(uintptr_t)page->physical);
    vnode_release(page->vnode);
    return result < 0 ? (int)result : 0;
}

int page_cache_write_back(vnode_t *vnode) {
    dirty_page_t pages[WRITE_BACK_BATCH];
    int result = 0;
    for (uint64_t taken; __atomic_load_n(&dirty_count, __ATOMIC_RELAXED) && (taken = dirty_pages_take(vnode, pages)); )
        for (uint64_t index = 0; index < taken; index++) {
            int page_result = dirty_page_write(&pages[index]);
            if (page_result < 0) result = page_result;
        }
    return result;
}

/* Walks only the vnode's own cached pages, so dropping a large file costs O(its cached pages). */
void page_cache_invalidate(vnode_t *vnode, uint64_t offset, uint64_t length) {
    if (!length || !vnode->cached_pages) return;
    uint64_t first = offset / PAGE_SIZE;
    uint64_t last = offset + length - 1 < offset ? UINT64_MAX / PAGE_SIZE : (offset + length - 1) / PAGE_SIZE;
    cached_page_t *victims = NULL;
    uint64_t flags = spinlock_acquire_save(&cache_lock);
    for (cached_page_t *entry = vnode->cached_pages, *next; entry; entry = next) {
        next = entry->vnode_next;
        if (entry->page_index < first || entry->page_index > last) continue;
        entry_remove(entry);
        entry->hash_next = victims;
        victims = entry;
    }
    spinlock_release_restore(&cache_lock, flags);
    while (victims) {
        cached_page_t *next = victims->hash_next;
        entry_free(victims);
        victims = next;
    }
}

/* One pass from the oldest entry; pages a mapping still references (count > 1) or not written back yet stay. */
uint64_t page_cache_reclaim(uint64_t page_count) {
    cached_page_t *victims = NULL;
    uint64_t freed = 0;
    uint64_t flags = spinlock_acquire_save(&cache_lock);
    for (cached_page_t *entry = oldest, *newer; entry && freed < page_count; entry = newer) {
        newer = entry->newer;
        if (entry->dirty || pmm_page_references(entry->physical) > 1) continue;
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
