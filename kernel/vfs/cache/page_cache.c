/* kernel/vfs/cache/page_cache.c — page cache for disk file contents: per-file radix trees, active/inactive LRU (see docs/kernel/memory.md). */
#include "page_cache.h"
#include "mm/physical/pmm.h"
#include "mm/virtual/vmm.h"
#include "mm/heap/heap.h"
#include "hal/cpu/spinlock.h"
#include "mm/reclaim/reclaim.h"
#include "mm/physical/page_owner.h"

#define PAGE_SIZE              4096ULL
#define TREE_SHIFT             6         /* 64 slots per radix tree node, as in Linux's xarray */
#define TREE_SLOTS             (1u << TREE_SHIFT)
#define TREE_HEIGHT_MAXIMUM    11        /* 11 levels of 6 bits cover a 64-bit page index */
#define WRITE_BACK_BATCH       16
#define RECLAIM_SCAN_FACTOR    4         /* inactive entries looked at per page wanted */

typedef enum { LIST_INACTIVE, LIST_ACTIVE, LIST_COUNT } lru_kind_t;

typedef struct cached_page {
    vnode_t            *vnode;
    uint64_t            page_index;
    uint64_t            physical;       /* the cache holds one reference */
    uint8_t             shared;         /* handed to a MAP_SHARED mapping: newer than the disk until written back */
    uint8_t             dirty;          /* a mapping wrote it (PTE dirty bit seen); on both dirty lists */
    uint8_t             active;         /* lru_kind_t: used again after it was read in */
    struct cached_page *victim_next;    /* batch freed after the lock is dropped */
    struct cached_page *newer;          /* its LRU list */
    struct cached_page *older;
    struct cached_page *dirty_next;     /* every dirty page, for sync */
    struct cached_page *dirty_previous;
    struct cached_page *vnode_dirty_next;   /* the vnode's dirty pages, for fsync */
    struct cached_page *vnode_dirty_previous;
} cached_page_t;

/* A vnode's pages are indexed by a radix tree; height 0 means vnode->page_tree is the page at index 0 itself. */
typedef struct tree_node {
    void     *slots[TREE_SLOTS];        /* child nodes, or cached pages at level 1 */
    uint64_t  present;                  /* one bit per non-empty slot */
} tree_node_t;

typedef struct dirty_page {
    vnode_t  *vnode;                    /* referenced */
    uint64_t  page_index;
    uint64_t  physical;                 /* referenced */
} dirty_page_t;

static slab_cache_t   entry_cache = SLAB_CACHE(cached_page_t);
static slab_cache_t   node_cache = SLAB_CACHE(tree_node_t);
/* Linux split LRU for file pages: a page read once stays inactive, a second use makes it active. */
typedef struct {
    cached_page_t *newest, *oldest;
    uint64_t       count;
} lru_list_t;

static lru_list_t     lru_lists[LIST_COUNT];
static cached_page_t *dirty_list;
static uint64_t       cached_count;
static uint64_t       shared_count;
static uint64_t       dirty_count;
static spinlock_t     cache_lock = SPINLOCK_INITIALIZER;

static int tree_too_low(uint8_t height, uint64_t page_index) {
    return height < TREE_HEIGHT_MAXIMUM && page_index >> (height * TREE_SHIFT) != 0;
}

static unsigned slot_offset(uint64_t page_index, uint8_t level) {
    return (page_index >> ((level - 1) * TREE_SHIFT)) & (TREE_SLOTS - 1);
}

static cached_page_t *lookup(const vnode_t *vnode, uint64_t page_index) {
    uint8_t height = vnode->page_tree_height;
    if (tree_too_low(height, page_index)) return NULL;
    void *slot = vnode->page_tree;
    for (uint8_t level = height; level > 0 && slot; level--)
        slot = ((tree_node_t *)slot)->slots[slot_offset(page_index, level)];
    return slot;
}

static tree_node_t *node_allocate(void) {
    tree_node_t *node = slab_allocate(&node_cache);
    if (node) *node = (tree_node_t){ 0 };
    return node;
}

/* Frees the empty nodes on page_index's path, bottom up, and drops root levels that only hold slot 0. */
static void tree_delete(vnode_t *vnode, uint64_t page_index) {
    if (tree_too_low(vnode->page_tree_height, page_index)) return;
    tree_node_t *path[TREE_HEIGHT_MAXIMUM];
    unsigned offsets[TREE_HEIGHT_MAXIMUM];
    void **slot = &vnode->page_tree;
    unsigned depth = 0;
    for (uint8_t level = vnode->page_tree_height; level > 0 && *slot; level--, depth++) {
        path[depth] = *slot;
        offsets[depth] = slot_offset(page_index, level);
        slot = &path[depth]->slots[offsets[depth]];
    }
    *slot = NULL;
    while (depth--) {
        path[depth]->present &= ~(1ULL << offsets[depth]);
        if (path[depth]->present) break;
        kfree(path[depth]);
        if (depth) path[depth - 1]->slots[offsets[depth - 1]] = NULL;
        else vnode->page_tree = NULL;
    }
    while (vnode->page_tree_height && (!vnode->page_tree || ((tree_node_t *)vnode->page_tree)->present <= 1)) {
        tree_node_t *root = vnode->page_tree;
        vnode->page_tree = root ? root->slots[0] : NULL;
        vnode->page_tree_height--;
        kfree(root);
    }
}

static int tree_insert(vnode_t *vnode, cached_page_t *entry) {
    uint64_t page_index = entry->page_index;
    while (tree_too_low(vnode->page_tree_height, page_index)) {
        tree_node_t *root = vnode->page_tree ? node_allocate() : NULL;
        if (vnode->page_tree && !root) return -1;
        if (root) { root->slots[0] = vnode->page_tree; root->present = 1; }
        vnode->page_tree = root;
        vnode->page_tree_height++;
    }
    void **slot = &vnode->page_tree;
    uint64_t *present = NULL;
    unsigned offset = 0;
    for (uint8_t level = vnode->page_tree_height; level > 0; level--) {
        if (!*slot && !(*slot = node_allocate())) { tree_delete(vnode, page_index); return -1; }
        if (present) *present |= 1ULL << offset;
        tree_node_t *node = *slot;
        offset = slot_offset(page_index, level);
        present = &node->present;
        slot = &node->slots[offset];
    }
    *slot = entry;
    if (present) *present |= 1ULL << offset;
    return 0;
}

/* The first page at or after start below node; start's low bits pick the first slot at each level. */
static cached_page_t *node_next(const tree_node_t *node, uint8_t level, uint64_t start) {
    uint64_t child_start = start;
    for (unsigned offset = slot_offset(start, level); offset < TREE_SLOTS; child_start = 0) {
        uint64_t remaining = node->present & (~0ULL << offset);
        if (!remaining) return NULL;
        unsigned found = (unsigned)__builtin_ctzll(remaining);
        if (level == 1) return node->slots[found];
        if (found != offset) child_start = 0;
        cached_page_t *page = node_next(node->slots[found], level - 1, child_start);
        if (page) return page;
        offset = found + 1;
    }
    return NULL;
}

/* The vnode's cached page with the lowest index at or after start, in O(tree height). */
static cached_page_t *tree_next(const vnode_t *vnode, uint64_t start) {
    if (!vnode->page_tree || tree_too_low(vnode->page_tree_height, start)) return NULL;
    if (!vnode->page_tree_height) return vnode->page_tree;
    return node_next(vnode->page_tree, vnode->page_tree_height, start);
}

static void lru_unlink(cached_page_t *entry) {
    lru_list_t *list = &lru_lists[entry->active];
    if (entry->newer) entry->newer->older = entry->older;
    else list->newest = entry->older;
    if (entry->older) entry->older->newer = entry->newer;
    else list->oldest = entry->newer;
    list->count--;
}

static void lru_push_newest(cached_page_t *entry, lru_kind_t kind) {
    lru_list_t *list = &lru_lists[kind];
    entry->active = (uint8_t)kind;
    entry->newer = NULL;
    entry->older = list->newest;
    if (list->newest) list->newest->newer = entry;
    else list->oldest = entry;
    list->newest = entry;
    list->count++;
}

static void lru_move(cached_page_t *entry, lru_kind_t kind) {
    lru_unlink(entry);
    lru_push_newest(entry, kind);
}

static int entry_insert(cached_page_t *entry) {
    if (tree_insert(entry->vnode, entry) < 0) return -1;
    lru_push_newest(entry, LIST_INACTIVE);
    cached_count++;
    return 0;
}

static void dirty_link(cached_page_t *entry) {
    entry->dirty = 1;
    entry->dirty_previous = NULL;
    entry->dirty_next = dirty_list;
    if (dirty_list) dirty_list->dirty_previous = entry;
    dirty_list = entry;
    entry->vnode_dirty_previous = NULL;
    entry->vnode_dirty_next = entry->vnode->dirty_pages;
    if (entry->vnode_dirty_next) entry->vnode_dirty_next->vnode_dirty_previous = entry;
    entry->vnode->dirty_pages = entry;
    dirty_count++;
}

static void dirty_unlink(cached_page_t *entry) {
    if (entry->dirty_previous) entry->dirty_previous->dirty_next = entry->dirty_next;
    else dirty_list = entry->dirty_next;
    if (entry->dirty_next) entry->dirty_next->dirty_previous = entry->dirty_previous;
    if (entry->vnode_dirty_previous) entry->vnode_dirty_previous->vnode_dirty_next = entry->vnode_dirty_next;
    else entry->vnode->dirty_pages = entry->vnode_dirty_next;
    if (entry->vnode_dirty_next) entry->vnode_dirty_next->vnode_dirty_previous = entry->vnode_dirty_previous;
    entry->dirty = 0;
    dirty_count--;
}

static void entry_remove(cached_page_t *entry) {
    tree_delete(entry->vnode, entry->page_index);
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
    uint64_t flags = spinlock_acquire_save(&cache_lock);
    cached_page_t *entry = lookup(vnode, page_index);
    if (entry) {
        pmm_page_reference(entry->physical);
        lru_move(entry, LIST_ACTIVE);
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
    if (!entry && entry_insert(created) == 0) entry = created;
    else if (!entry) loser = created;
    uint64_t physical = 0;
    if (entry) {
        entry_mark_shared(entry, shared);
        pmm_page_reference(entry->physical);
        physical = entry->physical;
    }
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

/* Moves up to WRITE_BACK_BATCH dirty pages of vnode (of any vnode when NULL) off the dirty lists. */
static uint64_t dirty_pages_take(vnode_t *vnode, dirty_page_t *pages) {
    uint64_t taken = 0;
    uint64_t flags = spinlock_acquire_save(&cache_lock);
    for (cached_page_t *entry; taken < WRITE_BACK_BATCH && (entry = vnode ? vnode->dirty_pages : dirty_list); ) {
        dirty_unlink(entry);
        vnode_retain(entry->vnode);
        pmm_page_reference(entry->physical);
        pages[taken++] = (dirty_page_t){ entry->vnode, entry->page_index, entry->physical };
    }
    spinlock_release_restore(&cache_lock, flags);
    return taken;
}

/* Writes one page, never past the end of the file, under the filesystem's lock (recursive when the caller holds it);
   like Linux, a failed page is reported once and not retried. */
static int dirty_page_write(const dirty_page_t *page) {
    int kernel = vfs_operation_begin(page->vnode);
    uint64_t position = page->page_index * PAGE_SIZE, size = page->vnode->size;
    int64_t result = 0;
    if (position < size)
        result = page->vnode->ops->write(page->vnode, phys_to_virt(page->physical), position,
                                         size - position < PAGE_SIZE ? size - position : PAGE_SIZE);
    vfs_operation_end(kernel);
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

/* Visits only the cached pages inside the range, each found in O(tree height). */
void page_cache_invalidate(vnode_t *vnode, uint64_t offset, uint64_t length) {
    if (!length || !vnode->page_tree) return;
    uint64_t first = offset / PAGE_SIZE;
    uint64_t last = offset + length - 1 < offset ? UINT64_MAX / PAGE_SIZE : (offset + length - 1) / PAGE_SIZE;
    cached_page_t *victims = NULL;
    uint64_t flags = spinlock_acquire_save(&cache_lock);
    for (cached_page_t *entry = tree_next(vnode, first); entry && entry->page_index <= last; ) {
        uint64_t page_index = entry->page_index;
        entry_remove(entry);
        entry->victim_next = victims;
        victims = entry;
        entry = page_index < UINT64_MAX ? tree_next(vnode, page_index + 1) : NULL;
    }
    spinlock_release_restore(&cache_lock, flags);
    while (victims) {
        cached_page_t *next = victims->victim_next;
        entry_free(victims);
        victims = next;
    }
}

/* Keeps the inactive list at least as long as the active one (Linux inactive_is_low), oldest active pages first. */
static void lists_balance(uint64_t limit) {
    for (uint64_t moved = 0; moved < limit && lru_lists[LIST_INACTIVE].count < lru_lists[LIST_ACTIVE].count; moved++)
        lru_move(lru_lists[LIST_ACTIVE].oldest, LIST_INACTIVE);
}

/* What one reclaim call has taken so far, to free once the cache lock is dropped. */
typedef struct reclaim_pass {
    reclaim_scope_t *scope;
    cached_page_t   *victims;
    uint64_t         wanted, freed;
} reclaim_pass_t;

/* Takes pages of list from the oldest, looking at limit of them; see docs/kernel/memory.md ("Memory cgroups"). */
static void list_reclaim(reclaim_pass_t *pass, int list, uint64_t limit) {
    cached_page_t *entry = lru_lists[list].oldest, *next;
    for (uint64_t scanned = 0; entry && pass->freed < pass->wanted && scanned < limit; scanned++, entry = next) {
        next = entry->newer;
        if (!page_owner_reclaimable(entry->physical, pass->scope)) continue;
        if (pmm_page_references(entry->physical) > 1) { if (list == LIST_INACTIVE) lru_move(entry, LIST_ACTIVE); continue; }
        if (entry->dirty) { if (list == LIST_INACTIVE) lru_move(entry, LIST_INACTIVE); continue; }
        entry_remove(entry);
        entry->victim_next = pass->victims;
        pass->victims = entry;
        pass->freed++;
    }
}

/* Frees up to page_count pages of scope: the inactive list, and for a cgroup's limit the active one too (docs/kernel/memory.md, "Memory cgroups"). */
uint64_t page_cache_reclaim(uint64_t page_count, reclaim_scope_t *scope) {
    reclaim_pass_t pass = { .scope = scope, .wanted = page_count };
    int scoped = scope && scope->group;
    uint64_t flags = spinlock_acquire_save(&cache_lock);
    lists_balance(page_count * RECLAIM_SCAN_FACTOR);
    list_reclaim(&pass, LIST_INACTIVE, scoped ? lru_lists[LIST_INACTIVE].count : page_count * RECLAIM_SCAN_FACTOR);
    if (scoped) list_reclaim(&pass, LIST_ACTIVE, lru_lists[LIST_ACTIVE].count);
    spinlock_release_restore(&cache_lock, flags);
    while (pass.victims) {
        cached_page_t *next = pass.victims->victim_next;
        entry_free(pass.victims);
        pass.victims = next;
    }
    return pass.freed;
}

uint64_t page_cache_pages(void) { return __atomic_load_n(&cached_count, __ATOMIC_RELAXED); }
uint64_t page_cache_inactive_pages(void) { return __atomic_load_n(&lru_lists[LIST_INACTIVE].count, __ATOMIC_RELAXED); }

int page_cache_holds(const vnode_t *vnode, uint64_t page_index, uint64_t physical) {
    uint64_t flags = spinlock_acquire_save(&cache_lock);
    const cached_page_t *entry = lookup(vnode, page_index);
    int held = entry && entry->physical == physical;
    spinlock_release_restore(&cache_lock, flags);
    return held;
}
