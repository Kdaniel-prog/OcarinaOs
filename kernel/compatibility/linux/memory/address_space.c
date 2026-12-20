#include "address_space.h"
#include "lib/crypto/random.h"
#include "compatibility/linux/process/task.h"
#include "mm/physical/pmm.h"
#include "mm/heap/heap.h"
#include "vfs/cache/page_cache.h"
#include "mm/reclaim/reclaim.h"
#include "mm/physical/page_owner.h"
#include "mm/reclaim/overcommit.h"
#include "mm/reclaim/swap/swap.h"
#include "hal/cpu/smp/tlb.h"
#include <stddef.h>

#define PTE_COPY_ON_WRITE   (1ULL << 10)   /* available bit: private page shared read-only, a write copies it */
#define PTE_LAZY_FREE       (1ULL << 52)   /* ignored bit: MADV_FREE, reclaim may drop the page while it stays clean */
#define PTE_SOFTWARE_BITS   (VMM_OWNED_PAGE | PTE_COPY_ON_WRITE)
#define PTE_MEMORY_TYPE_BITS (VMM_WRITE_THROUGH | VMM_CACHE_DISABLE | VMM_PAT_SMALL)   /* a device page's PAT entry, kept by mprotect */
#define PAGE_TABLE_SPAN     (VMM_ENTRIES_PER_TABLE * USER_PAGE_SIZE)
#define HIGH_WATER_SAMPLE_BYTES (1ULL << 20)   /* releases of this size or more record the peak resident set first */
#define BRK_LIMIT               (1ULL << 30)   /* the heap grows at most this far past its start */
#define GATHER_PAGE_BATCH   32             /* pages freed per TLB shootdown; 256 bytes of stack */

static slab_cache_t region_cache = SLAB_CACHE(memory_region_t);

static uint64_t page_down(uint64_t value) { return value & ~(USER_PAGE_SIZE - 1); }
static uint64_t page_up(uint64_t value)   { return (value + USER_PAGE_SIZE - 1) & ~(USER_PAGE_SIZE - 1); }

/* Other CPUs may run threads of this address space (docs/kernel/scheduler.md, "TLB shootdown"). */
static void flush_page(const address_space_t *space, uint64_t address) {
    tlb_shootdown_range((uint64_t)space->pagemap, address, address + USER_PAGE_SIZE);
}

static void flush_all(const address_space_t *space) {
    tlb_shootdown_all((uint64_t)space->pagemap);
}

/* ── The space lock: shared for page faults and reclaim, exclusive for changes to the region tree ── */

static int shared_acquire(address_space_t *space, int no_wait) {
    if (no_wait) return read_write_lock_read_try(&space->lock);
    read_write_lock_read(&space->lock);
    return 1;
}

static void exclusive_begin(address_space_t *space) { read_write_lock_write(&space->lock); }
static void exclusive_end(address_space_t *space)   { read_write_lock_write_release(&space->lock); }

/* Under the shared lock other faults and reclaim change PTEs too, so a PTE only changes from the value just read. */
static int pte_replace(uint64_t *pte, uint64_t expected, uint64_t entry) {
    return __atomic_compare_exchange_n(pte, &expected, entry, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

static uint64_t protection_to_pte_flags(uint32_t protection) {
    uint64_t flags = VMM_PRESENT;
    if (protection & (PROT_READ | PROT_WRITE | PROT_EXEC)) flags |= VMM_USER;
    if (protection & PROT_WRITE) flags |= VMM_WRITABLE;
    if (!(protection & PROT_EXEC)) flags |= VMM_NX;
    return flags;
}

/* Keeps copy-on-write pages read-only whatever the region allows. */
static uint64_t pte_with_protection(uint64_t pte, uint32_t protection) {
    uint64_t flags = protection_to_pte_flags(protection);
    if (pte & PTE_COPY_ON_WRITE) flags &= ~VMM_WRITABLE;
    return (pte & (VMM_ADDRESS_MASK | PTE_SOFTWARE_BITS | PTE_MEMORY_TYPE_BITS | VMM_DIRTY)) | flags;
}

/* Only a fault that may sleep reclaims, throttles or waits for the OOM killer. */
static void *new_page(uint64_t *physical_out, int may_wait) {
    void *allocated = may_wait ? page_allocate_reclaiming(MEMORY_TAG) : page_allocate_without_waiting(MEMORY_TAG);
    uint64_t physical = (uint64_t)(uintptr_t)allocated;
    if (!physical) return NULL;
    *physical_out = physical;
    return phys_to_virt(physical);
}

static void *zeroed_page(uint64_t *physical_out, int may_wait) {
    void *page = new_page(physical_out, may_wait);
    if (page) memory_set(page, 0, USER_PAGE_SIZE);
    return page;
}

/* ── TLB gather: one shootdown per batch, pages freed only after it (Linux mmu_gather) ── */

typedef struct {
    const address_space_t *space;
    uint64_t               start, end;   /* span of the PTEs changed since the last flush; empty when start >= end */
    uint32_t               page_count;
    uint64_t               pages[GATHER_PAGE_BATCH];
} tlb_gather_t;

static void gather_reset(tlb_gather_t *gather) {
    gather->start = UINT64_MAX;
    gather->end = 0;
    gather->page_count = 0;
}

static void gather_begin(tlb_gather_t *gather, const address_space_t *space) {
    gather->space = space;
    gather_reset(gather);
}

static void gather_address(tlb_gather_t *gather, uint64_t address) {
    if (address < gather->start) gather->start = address;
    if (address + USER_PAGE_SIZE > gather->end) gather->end = address + USER_PAGE_SIZE;
}

static void gather_flush(tlb_gather_t *gather) {
    if (gather->start < gather->end) tlb_shootdown_range((uint64_t)gather->space->pagemap, gather->start, gather->end);
    for (uint32_t index = 0; index < gather->page_count; index++) pmm_free((void *)gather->pages[index]);
    gather_reset(gather);
}

static void gather_page(tlb_gather_t *gather, uint64_t physical) {
    if (gather->page_count == GATHER_PAGE_BATCH) gather_flush(gather);
    gather->pages[gather->page_count++] = physical;
}

/* ── Region tree ─────────────────────────────────────────────────────── */

static memory_region_t *region_of(range_node_t *node) {
    return node ? RANGE_ENTRY(node, memory_region_t, range) : NULL;
}

static memory_region_t *region_next(const memory_region_t *region) {
    return region_of(region->range.next);
}

/* The region containing address, or the first one above it. */
static memory_region_t *region_first_ending_above(address_space_t *space, uint64_t address) {
    return region_of(range_tree_first_ending_above(&space->regions, address));
}

address_space_t *address_space_create(pagemap_t *pagemap) {
    address_space_t *space = kmalloc(sizeof(address_space_t));
    if (!space) return NULL;
    memory_set(space, 0, sizeof(address_space_t));
    space->reference_count = 1;
    read_write_lock_initialize(&space->lock);
    space->pagemap = pagemap;
    range_tree_initialize(&space->regions, 0);
    space->limits = (address_space_limits_t){ RLIM_INFINITY, RLIM_INFINITY, RLIM_INFINITY, RLIM_INFINITY };
    address_space_choose_layout(space, 0);
    return space;
}

/* Linux x86-64: 28 bits of pages for mmap and PIE (arch_mmap_rnd), 22 bits for the stack (STACK_RND_MASK), 1 GiB for brk. */
void address_space_choose_layout(address_space_t *space, int randomize) {
    address_space_layout_t *layout = &space->layout;
    layout->executable_base = USER_EXECUTABLE_BASE;
    layout->mmap_top        = USER_MMAP_TOP;
    layout->stack_top       = USER_STACK_TOP;
    layout->stack_gap       = 0;
    layout->brk_gap         = 0;
    if (!randomize) return;
    layout->executable_base += (random_u64() & LAYOUT_MMAP_RANDOM_MASK) * USER_PAGE_SIZE;
    layout->mmap_top        -= (random_u64() & LAYOUT_MMAP_RANDOM_MASK) * USER_PAGE_SIZE;
    layout->stack_top       -= (random_u64() & LAYOUT_STACK_RANDOM_MASK) * USER_PAGE_SIZE;
    layout->stack_gap        = (random_u64() % LAYOUT_STACK_GAP_LIMIT) & ~15ULL;
    layout->brk_gap          = (random_u64() & LAYOUT_BRK_RANDOM_MASK) * USER_PAGE_SIZE;
}

memory_region_t *address_space_next_region(address_space_t *space, uint64_t address) {
    return region_first_ending_above(space, address);
}

memory_region_t *address_space_find(address_space_t *space, uint64_t address) {
    return region_of(range_tree_find(&space->regions, address));
}

/* ── Accounting: every change to the tree goes through these, so total_bytes and data_bytes stay exact ── */

static uint64_t region_length(const memory_region_t *region) { return region->range.end - region->range.start; }

/* Linux is_data_mapping: private and writable, not a stack. */
static int region_is_data(const memory_region_t *region) {
    return (region->kind == REGION_ANONYMOUS || region->kind == REGION_FILE_PRIVATE) &&
           (region->protection & PROT_WRITE) && !region->grows_down;
}

static void region_account(address_space_t *space, const memory_region_t *region, int add) {
    uint64_t length = region_length(region);
    space->total_bytes += add ? length : 0 - length;
    if (region_is_data(region)) space->data_bytes += add ? length : 0 - length;
    if (region->locked) space->locked_bytes += add ? length : 0 - length;
    if (!region->committed) return;
    space->committed_bytes += add ? length : 0 - length;
    commit_add(add ? (int64_t)(length / USER_PAGE_SIZE) : -(int64_t)(length / USER_PAGE_SIZE));
}

/* Linux accountable_mapping: private writable memory may need its own pages later, so it is promised up front. */
static int region_commits(const memory_region_t *region) {
    return (region->kind == REGION_ANONYMOUS || region->kind == REGION_FILE_PRIVATE) &&
           (region->protection & PROT_WRITE) && !region->no_reserve;
}

static void region_link(address_space_t *space, memory_region_t *region) {
    range_tree_insert(&space->regions, &region->range);
    region_account(space, region, 1);
}

static void region_unlink(address_space_t *space, memory_region_t *region) {
    region_account(space, region, 0);
    range_tree_remove(&space->regions, &region->range);
}

static void region_set_bounds(address_space_t *space, memory_region_t *region, uint64_t start, uint64_t end) {
    region_account(space, region, 0);
    range_tree_resize(&space->regions, &region->range, start, end);
    region_account(space, region, 1);
}

static int within_limit(uint64_t used, uint64_t added, uint64_t limit) {
    return limit == RLIM_INFINITY || (added <= limit && used <= limit - added);
}

/* RLIMIT_AS, RLIMIT_DATA and the commit limit for added bytes of a mapping like shape (Linux may_expand_vm). */
static int limits_allow(const address_space_t *space, const memory_region_t *shape, uint64_t added) {
    if (!within_limit(space->total_bytes, added, space->limits.total)) return 0;
    if (shape->committed && !commit_allowed(added / USER_PAGE_SIZE)) return 0;
    return !region_is_data(shape) || within_limit(space->data_bytes, added, space->limits.data);
}

/* A shared file region that may write counts in vnode->writable_mappings, which F_SEAL_WRITE needs at 0 (Linux i_mmap_writable). */
static int region_counts_writable(const memory_region_t *region) {
    return region->kind == REGION_FILE_SHARED && !region->write_denied;
}

/* A copy of a counted region, or a new one while address_space_map holds a claim: the count is positive already. */
static void region_vnode_take(memory_region_t *region) {
    if (!region->vnode) return;
    vnode_retain(region->vnode);
    if (region_counts_writable(region)) __atomic_add_fetch(&region->vnode->writable_mappings, 1, __ATOMIC_RELAXED);
}

static void region_vnode_drop(memory_region_t *region) {
    if (!region->vnode) return;
    if (region_counts_writable(region)) vnode_writable_mapping_release(region->vnode);
    vnode_release(region->vnode);
}

static memory_region_t *region_duplicate(const memory_region_t *source) {
    memory_region_t *copy = slab_allocate(&region_cache);
    if (!copy) return NULL;
    *copy = *source;
    region_vnode_take(copy);
    return copy;
}

/* The region now starts delta bytes further into its backing. */
static void backing_advance(memory_region_t *region, uint64_t delta) {
    region->file_offset += delta;
    region->file_bytes = region->file_bytes > delta ? region->file_bytes - delta : 0;
    if (region->kind == REGION_DEVICE) region->device_physical += delta;
}

/* Splits region at address (inside it); the upper half becomes the next region. */
static int region_split(address_space_t *space, memory_region_t *region, uint64_t address) {
    memory_region_t *upper = region_duplicate(region);
    if (!upper) return -ENOMEM;
    backing_advance(upper, address - region->range.start);
    upper->range.start = address;
    region_set_bounds(space, region, region->range.start, address);
    region_link(space, upper);
    return 0;
}

static void region_free(memory_region_t *region) {
    region_vnode_drop(region);
    kfree(region);
}

/* Removed regions wait on a chain through range.next until the TLB flush is done. */
static void removed_push(memory_region_t **removed, memory_region_t *region) {
    region->range.next = *removed ? &(*removed)->range : NULL;
    *removed = region;
}

static void removed_free(memory_region_t *removed) {
    while (removed) {
        memory_region_t *next = region_of(removed->range.next);
        region_free(removed);
        removed = next;
    }
}

/* Neighbours that map the same backing contiguously with the same rights (Linux vma_merge). */
static int regions_mergeable(const memory_region_t *lower, const memory_region_t *upper) {
    if (lower->range.end != upper->range.start || lower->kind != upper->kind || lower->vnode != upper->vnode ||
        lower->protection != upper->protection || lower->grows_down != upper->grows_down ||
        lower->write_denied != upper->write_denied || lower->locked != upper->locked ||
        lower->committed != upper->committed || lower->no_reserve != upper->no_reserve)
        return 0;
    uint64_t length = lower->range.end - lower->range.start;
    if (lower->kind == REGION_ANONYMOUS) return 1;
    if (lower->kind == REGION_DEVICE) return lower->device_physical + length == upper->device_physical;
    if (lower->file_offset + length != upper->file_offset) return 0;
    return lower->file_bytes > length ? upper->file_bytes == lower->file_bytes - length : upper->file_bytes == 0;
}

/* Joins every mergeable pair from the region touching start to the one touching end. */
static void regions_merge(address_space_t *space, uint64_t start, uint64_t end) {
    memory_region_t *region = region_first_ending_above(space, start ? start - 1 : 0);
    while (region && region->range.start <= end) {
        memory_region_t *next = region_next(region);
        if (!next || !regions_mergeable(region, next)) {
            region = next;
            continue;
        }
        uint64_t end = next->range.end;
        region_unlink(space, next);
        region_set_bounds(space, region, region->range.start, end);
        region_free(next);   /* region keeps a reference to the same vnode, so this is not the last one */
    }
}

/* Shared mappings of disk files: their written pages go back to the file (docs/kernel/filesystems.md#durability). */
static int region_writes_back(const memory_region_t *region) {
    return region->kind == REGION_FILE_SHARED && region->vnode->ops->page == page_cache_shared_page;
}

static uint64_t region_file_page(const memory_region_t *region, uint64_t address) {
    return (region->file_offset + address - region->range.start) / USER_PAGE_SIZE;
}

/* Hands the CPU's dirty bit of a shared file page to the page cache, which writes the page back later. */
static void dirty_bit_transfer(const memory_region_t *region, uint64_t *pte, uint64_t address) {
    if (!(__atomic_fetch_and(pte, ~VMM_DIRTY, __ATOMIC_ACQ_REL) & VMM_DIRTY)) return;
    page_cache_mark_dirty(region->vnode, region_file_page(region, address));
}

/* ── Page table range operations ─────────────────────────────────────── */

typedef struct {
    tlb_gather_t          *gather;
    const memory_region_t *region;
} region_walk_t;

static void zap_visit(page_table_walk_t *walk, uint64_t *pte, uint64_t address) {
    region_walk_t *context = walk->context;
    uint64_t entry = __atomic_exchange_n(pte, 0, __ATOMIC_ACQ_REL);
    if (swap_pte_is_entry(entry)) {   /* not present, so no TLB entry to flush */
        swap_free(swap_entry_from_pte(entry));
        return;
    }
    if ((entry & VMM_DIRTY) && region_writes_back(context->region))
        page_cache_mark_dirty(context->region->vnode, region_file_page(context->region, address));
    gather_address(context->gather, address);
    if (entry & VMM_OWNED_PAGE) gather_page(context->gather, entry & VMM_ADDRESS_MASK);
}

/* Unmaps the pages of region inside [start, end); the gather frees them after its flush. */
static void region_zap(tlb_gather_t *gather, const memory_region_t *region, uint64_t start, uint64_t end) {
    region_walk_t context = { .gather = gather, .region = region };
    vmm_walk_range(&(page_table_walk_t){ .pagemap = gather->space->pagemap, .start = start, .end = end,
                                         .visit = zap_visit, .context = &context, .non_present = 1 });
}

static void protect_visit(page_table_walk_t *walk, uint64_t *pte, uint64_t address) {
    region_walk_t *context = walk->context;
    uint64_t entry = __atomic_exchange_n(pte, 0, __ATOMIC_ACQ_REL);
    *pte = pte_with_protection(entry, context->region->protection);
    gather_address(context->gather, address);
}

static void sync_visit(page_table_walk_t *walk, uint64_t *pte, uint64_t address) {
    region_walk_t *context = walk->context;
    if (!(*pte & VMM_DIRTY)) return;
    dirty_bit_transfer(context->region, pte, address);
    gather_address(context->gather, address);
}

/* Runs visit over the present PTEs of region inside [start, end). */
static void region_walk(region_walk_t *context, uint64_t start, uint64_t end,
                        void (*visit)(page_table_walk_t *walk, uint64_t *pte, uint64_t address)) {
    vmm_walk_range(&(page_table_walk_t){ .pagemap = context->gather->space->pagemap, .start = start, .end = end,
                                         .visit = visit, .context = context });
}

static uint64_t maximum(uint64_t first, uint64_t second) { return first > second ? first : second; }
static uint64_t minimum(uint64_t first, uint64_t second) { return first < second ? first : second; }

/* A page-table walk per munmap would cost more than small releases are worth: only large ones are sampled. */
static void sample_high_water(address_space_t *space, uint64_t length) {
    if (length >= HIGH_WATER_SAMPLE_BYTES) address_space_note_high_water(space);
}

static int unmap_held(address_space_t *space, uint64_t start, uint64_t length) {
    if (start & (USER_PAGE_SIZE - 1)) return -EINVAL;
    uint64_t end = page_up(start + length);
    if (end <= start || end > USER_SPACE_END) return -EINVAL;
    sample_high_water(space, end - start);
    tlb_gather_t gather;
    gather_begin(&gather, space);
    memory_region_t *removed = NULL;
    int result = 0;
    memory_region_t *region = region_first_ending_above(space, start);
    while (region && region->range.start < end) {
        if (region->range.start < start) {
            if (region_split(space, region, start) < 0) { result = -ENOMEM; break; }
            region = region_next(region);
            continue;
        }
        if (region->range.end > end && region_split(space, region, end) < 0) { result = -ENOMEM; break; }
        memory_region_t *next = region_next(region);
        region_zap(&gather, region, region->range.start, region->range.end);
        region_unlink(space, region);
        removed_push(&removed, region);
        region = next;
    }
    gather_flush(&gather);
    removed_free(removed);   /* after the flush: dropping the last vnode reference may sleep */
    return result;
}

static int discard_held(address_space_t *space, uint64_t start, uint64_t end) {
    sample_high_water(space, end - start);
    tlb_gather_t gather;
    gather_begin(&gather, space);
    int result = 0;
    uint64_t covered = start;
    memory_region_t *region = region_first_ending_above(space, start);
    for (; region && region->range.start < end; region = region_next(region)) {
        if (region->range.start > covered) result = -ENOMEM;
        region_zap(&gather, region, maximum(start, region->range.start), minimum(end, region->range.end));
        covered = region->range.end;
    }
    gather_flush(&gather);
    return covered < end ? -ENOMEM : result;
}

/* A clean private page that only this space holds: reclaim may free it until a write sets the dirty bit again. */
static void lazy_free_visit(page_table_walk_t *walk, uint64_t *pte, uint64_t address) {
    region_walk_t *context = walk->context;
    uint64_t entry = *pte;
    if (!(entry & VMM_PRESENT) || !(entry & VMM_OWNED_PAGE) || pmm_page_references(entry & VMM_ADDRESS_MASK) != 1) return;
    __atomic_fetch_and(pte, ~VMM_DIRTY, __ATOMIC_ACQ_REL);
    __atomic_fetch_or(pte, PTE_LAZY_FREE, __ATOMIC_ACQ_REL);
    gather_address(context->gather, address);
}

/* Linux madvise_free: private anonymous, unlocked mappings only (EINVAL), holes give ENOMEM. */
static int lazy_free_held(address_space_t *space, uint64_t start, uint64_t end) {
    sample_high_water(space, end - start);
    uint64_t covered = start;
    for (memory_region_t *region = region_first_ending_above(space, start); region && region->range.start < end;
         region = region_next(region)) {
        if (region->kind != REGION_ANONYMOUS || region->locked) return -EINVAL;
        if (region->range.start > covered) return -ENOMEM;
        covered = region->range.end;
    }
    if (covered < end) return -ENOMEM;
    tlb_gather_t gather;
    gather_begin(&gather, space);
    for (memory_region_t *region = region_first_ending_above(space, start); region && region->range.start < end;
         region = region_next(region)) {
        region_walk_t context = { .gather = &gather, .region = region };
        region_walk(&context, maximum(start, region->range.start), minimum(end, region->range.end), lazy_free_visit);
    }
    gather_flush(&gather);
    return 0;
}

/* ── mlock ───────────────────────────────────────────────────────────── */

/* [start, end) fully mapped and the newly locked bytes within RLIMIT_MEMLOCK (Linux: EPERM when the limit is 0). */
static int lock_allowed(address_space_t *space, uint64_t start, uint64_t end, lock_mode_t mode) {
    uint64_t covered = start, added = 0;
    for (memory_region_t *region = region_first_ending_above(space, start); covered < end; region = region_next(region)) {
        if (!region || region->range.start > covered) return -ENOMEM;
        if (!region->locked) added += minimum(end, region->range.end) - maximum(start, region->range.start);
        covered = region->range.end;
    }
    if (mode == LOCK_NONE) return 0;
    if (!space->limits.locked) return -EPERM;
    return within_limit(space->locked_bytes, added, space->limits.locked) ? 0 : -ENOMEM;
}

static void region_set_locked(address_space_t *space, memory_region_t *region, int locked) {
    region_account(space, region, 0);
    region->locked = (uint8_t)locked;
    region_account(space, region, 1);
}

static int fault_held(address_space_t *space, uint64_t address, int write);

/* Faults every accessible page in: writes for private writable mappings, so copy-on-write is resolved up front. */
static void lock_populate(address_space_t *space, uint64_t start, uint64_t end) {
    for (uint64_t cursor = start; cursor < end; ) {
        memory_region_t *region = region_first_ending_above(space, cursor);
        if (!region || region->range.start >= end) return;
        uint64_t region_end = minimum(end, region->range.end);
        int write = (region->protection & PROT_WRITE) && region->kind != REGION_FILE_SHARED;
        int accessible = (region->protection & (PROT_READ | PROT_WRITE | PROT_EXEC)) != 0;
        for (uint64_t address = maximum(cursor, region->range.start); accessible && address < region_end; address += USER_PAGE_SIZE)
            fault_held(space, address, write);
        cursor = region_end;   /* faults never change the tree beyond growing a stack downwards */
    }
}

static int memory_lock_held(address_space_t *space, uint64_t start, uint64_t end, lock_mode_t mode) {
    int result = lock_allowed(space, start, end, mode);
    if (result < 0) return result;
    memory_region_t *region = region_first_ending_above(space, start);
    while (region && region->range.start < end) {
        if (region->range.start < start) {
            if (region_split(space, region, start) < 0) return -ENOMEM;
            region = region_next(region);
            continue;
        }
        if (region->range.end > end && region_split(space, region, end) < 0) return -ENOMEM;
        region_set_locked(space, region, mode != LOCK_NONE);
        region = region_next(region);
    }
    regions_merge(space, start, end);
    if (mode == LOCK_POPULATE) lock_populate(space, start, end);
    return 0;
}

static int memory_lock_all_held(address_space_t *space, lock_mode_t mode, int current, int future) {
    if (mode != LOCK_NONE && !space->limits.locked) return -EPERM;
    if (mode != LOCK_NONE && current && !within_limit(0, space->total_bytes, space->limits.locked)) return -ENOMEM;
    space->lock_future = mode != LOCK_NONE && future;
    if (!current) return 0;
    for (memory_region_t *region = region_of(space->regions.first); region; region = region_next(region))
        region_set_locked(space, region, mode != LOCK_NONE);
    regions_merge(space, 0, USER_SPACE_END);
    if (mode == LOCK_POPULATE) lock_populate(space, 0, USER_SPACE_END);
    return 0;
}

typedef struct {
    address_space_usage_t *usage;
    uint64_t               last_table;   /* PAGE_TABLE_SPAN index of the last PTE seen, + 1 */
} usage_walk_t;

static void usage_visit(page_table_walk_t *walk, uint64_t *pte, uint64_t address) {
    usage_walk_t *context = walk->context;
    if (*pte & VMM_PRESENT) context->usage->resident_pages++;
    else if (swap_pte_is_entry(*pte)) context->usage->swapped_pages++;
    if (address / PAGE_TABLE_SPAN + 1 != context->last_table) context->usage->page_table_pages++;
    context->last_table = address / PAGE_TABLE_SPAN + 1;
}

void address_space_usage(address_space_t *space, address_space_usage_t *usage) {
    *usage = (address_space_usage_t){ 0 };
    usage_walk_t context = { .usage = usage, .last_table = 0 };
    vmm_walk_range(&(page_table_walk_t){ .pagemap = space->pagemap, .start = 0, .end = USER_SPACE_END,
                                         .visit = usage_visit, .context = &context, .non_present = 1 });
}

void address_space_note_high_water(address_space_t *space) {
    address_space_usage_t usage;
    address_space_usage(space, &usage);
    if (usage.resident_pages > space->resident_high_water) space->resident_high_water = usage.resident_pages;
}

/* ── Reclaim: a clock over the page tables; the accessed bit gives every page a second chance ──
   It holds the space shared, like a fault: each PTE only changes from the value its decision was made on. */

#define SWAP_OUT_BATCH 32   /* pages whose PTE became a swap entry, written after one TLB flush */

typedef struct {
    address_space_t       *space;
    tlb_gather_t          *gather;
    const memory_region_t *region;
    reclaim_scan_t        *scan;
    swap_entry_t           swapped[SWAP_OUT_BATCH];
    uint32_t               swapped_count;
} reclaim_walk_t;

/* A file page whose PTE can go: the page cache (or a boot module) still has it, so a fault maps it again. */
static int file_page_droppable(const memory_region_t *region, uint64_t entry, uint64_t address) {
    if (region->kind == REGION_FILE_SHARED) return region_writes_back(region);
    if (region->kind != REGION_FILE_PRIVATE) return 0;
    if (!(entry & VMM_OWNED_PAGE)) return 1;
    return (entry & PTE_COPY_ON_WRITE) &&
           page_cache_holds(region->vnode, region_file_page(region, address), entry & VMM_ADDRESS_MASK);
}

/* MADV_FREE page still clean: freed; a write since then keeps it as a normal page. */
static void lazy_free_drop(reclaim_walk_t *context, uint64_t *pte, uint64_t entry, uint64_t address) {
    if (entry & VMM_DIRTY) {
        __atomic_fetch_and(pte, ~PTE_LAZY_FREE, __ATOMIC_ACQ_REL);
        return;
    }
    if (!pte_replace(pte, entry, 0)) return;   /* written or changed meanwhile */
    gather_address(context->gather, address);
    gather_page(context->gather, entry & VMM_ADDRESS_MASK);
    context->scan->freed++;
}

static void file_page_drop(reclaim_walk_t *context, uint64_t *pte, uint64_t entry, uint64_t address) {
    if (!pte_replace(pte, entry, 0)) return;
    if ((entry & VMM_DIRTY) && region_writes_back(context->region))
        page_cache_mark_dirty(context->region->vnode, region_file_page(context->region, address));
    gather_address(context->gather, address);
    if (entry & VMM_OWNED_PAGE) gather_page(context->gather, entry & VMM_ADDRESS_MASK);
    context->scan->unmapped++;
}

/* Private pages only this PTE holds: anonymous memory and copied pages of private file mappings. */
static int page_swappable(const memory_region_t *region, uint64_t entry) {
    if (region->kind != REGION_ANONYMOUS && region->kind != REGION_FILE_PRIVATE) return 0;
    return (entry & VMM_OWNED_PAGE) && !(entry & PTE_LAZY_FREE) && pmm_page_references(entry & VMM_ADDRESS_MASK) == 1;
}

/* The swap cache holds the page from now on, so a fault before the write finds it there (Linux add_to_swap). */
static void page_swap_out(reclaim_walk_t *context, uint64_t *pte, uint64_t entry, uint64_t address) {
    uint64_t physical = entry & VMM_ADDRESS_MASK;
    uint32_t owner = pmm_page_owner(physical);
    if (!swap_owner_reserve(owner)) return;   /* the page's cgroup is at memory.swap.max */
    swap_entry_t swap = swap_allocate();
    if (!swap) {
        swap_owner_release(owner);
        context->scan->swap = 0;
        return;
    }
    if (!swap_cache_add(swap, physical)) {
        swap_owner_release(owner);
        swap_free(swap);
        return;
    }
    swap_slot_owner_set(swap, owner);
    if (!pte_replace(pte, entry, swap_entry_to_pte(swap))) {   /* used or changed meanwhile: the slot goes back */
        swap_free(swap);
        return;
    }
    gather_address(context->gather, address);
    gather_page(context->gather, physical);
    context->swapped[context->swapped_count++] = swap;
    context->scan->freed++;
}

static void reclaim_visit(page_table_walk_t *walk, uint64_t *pte, uint64_t address) {
    reclaim_walk_t *context = walk->context;
    reclaim_scan_t *scan = context->scan;
    uint64_t entry = *pte;
    if (!(entry & VMM_PRESENT)) return;
    __atomic_store_n(&context->space->reclaim_cursor, address + USER_PAGE_SIZE, __ATOMIC_RELAXED);   /* a hint other reclaimers share */
    if (++scan->scanned >= scan->budget || scan->freed + scan->unmapped + 1 >= scan->target ||
        context->swapped_count + 1 >= SWAP_OUT_BATCH)
        walk->stopped = 1;
    if (!page_owner_reclaimable(entry & VMM_ADDRESS_MASK, scan->scope)) return;
    if (entry & VMM_ACCESSED) {   /* x86 needs no TLB flush to clear the accessed bit (Linux ptep_clear_flush_young) */
        __atomic_fetch_and(pte, ~VMM_ACCESSED, __ATOMIC_ACQ_REL);
        return;
    }
    const memory_region_t *region = context->region;
    if (region->kind == REGION_ANONYMOUS) {
        int exclusive = (entry & VMM_OWNED_PAGE) && pmm_page_references(entry & VMM_ADDRESS_MASK) == 1;
        if (exclusive && (entry & PTE_LAZY_FREE)) lazy_free_drop(context, pte, entry, address);
        else if (scan->swap && page_swappable(region, entry)) page_swap_out(context, pte, entry, address);
        return;
    }
    if (file_page_droppable(region, entry, address)) file_page_drop(context, pte, entry, address);
    else if (scan->swap && page_swappable(region, entry)) page_swap_out(context, pte, entry, address);
}

/* After the flush no CPU can write the pages any more, so their contents go to swap. */
static void swapped_pages_write(reclaim_walk_t *context) {
    for (uint32_t index = 0; index < context->swapped_count; index++) swap_write_out(context->swapped[index]);
    context->swapped_count = 0;
}

/* No page of these can go: locked and device memory, and shared file pages nothing writes back (ramfs, memfd: no shmem swap). */
static int region_reclaimable(const memory_region_t *region) {
    if (region->locked || region->kind == REGION_DEVICE) return 0;
    return region->kind != REGION_FILE_SHARED || region_writes_back(region);
}

/* Walks from the cursor to the end of the space and wraps once, past regions with nothing to reclaim. Other spaces are
   only try-locked, because the caller may hold a space lock; the space the caller's own fault holds is scanned under
   that lock, so a thread at its cgroup's memory.max can swap out its own process while a writer waits. */
void address_space_reclaim(address_space_t *space, reclaim_scan_t *scan) {
    linux_thread_t *thread = linux_current_thread();
    int held = thread && thread->space_faulting == space;
    if (!held && !read_write_lock_read_try(&space->lock)) return;
    tlb_gather_t gather;
    gather_begin(&gather, space);
    reclaim_walk_t context = { .space = space, .gather = &gather, .scan = scan };
    uint64_t start = __atomic_load_n(&space->reclaim_cursor, __ATOMIC_RELAXED);
    for (int pass = 0; pass < 2 && scan->scanned < scan->budget && scan->freed + scan->unmapped < scan->target; pass++) {
        memory_region_t *region = region_first_ending_above(space, pass ? 0 : start);
        for (; region && (!pass || region->range.start < start); region = region_next(region)) {
            if (!region_reclaimable(region)) continue;
            context.region = region;
            page_table_walk_t walk = { .pagemap = space->pagemap, .start = maximum(region->range.start, pass ? 0 : start),
                                       .end = region->range.end, .visit = reclaim_visit, .context = &context };
            vmm_walk_range(&walk);
            if (walk.stopped) break;
        }
        if (!region) __atomic_store_n(&space->reclaim_cursor, 0, __ATOMIC_RELAXED);
    }
    gather_flush(&gather);
    if (!held) read_write_lock_read_release(&space->lock);
    swapped_pages_write(&context);   /* may sleep on the disk; the swap cache holds the pages meanwhile */
}

/* The file of the next written-back region from *cursor, referenced; the tree may change while a sync sleeps. */
static vnode_t *written_back_vnode_next(address_space_t *space, uint64_t *cursor, uint64_t end) {
    shared_acquire(space, 0);
    memory_region_t *region = region_first_ending_above(space, *cursor);
    while (region && region->range.start < end && !region_writes_back(region)) region = region_next(region);
    vnode_t *vnode = NULL;
    if (region && region->range.start < end) {
        vnode = region->vnode;
        vnode_retain(vnode);
        *cursor = region->range.end;
    }
    read_write_lock_read_release(&space->lock);
    return vnode;
}

/* msync: the dirty bits of shared file pages go to the page cache; synchronous also writes those files back. */
int address_space_sync(address_space_t *space, uint64_t start, uint64_t end, int synchronous) {
    exclusive_begin(space);
    tlb_gather_t gather;
    gather_begin(&gather, space);
    int result = 0;
    uint64_t covered = start;
    memory_region_t *region = region_first_ending_above(space, start);
    for (; region && region->range.start < end; region = region_next(region)) {
        if (region->range.start > covered) result = -ENOMEM;
        covered = region->range.end;
        if (!region_writes_back(region)) continue;
        region_walk_t context = { .gather = &gather, .region = region };
        region_walk(&context, maximum(start, region->range.start), minimum(end, region->range.end), sync_visit);
    }
    gather_flush(&gather);
    exclusive_end(space);
    if (covered < end) result = -ENOMEM;
    for (uint64_t cursor = start; synchronous && cursor < end; ) {
        vnode_t *vnode = written_back_vnode_next(space, &cursor, end);
        if (!vnode) break;
        int sync_result = vfs_sync(vnode);
        vnode_release(vnode);
        if (sync_result < 0 && result == 0) result = sync_result;
    }
    return result;
}

/* ── mmap and mprotect ───────────────────────────────────────────────── */

/* [start, start + length) lies in user space without wrapping. */
static int range_is_user(uint64_t start, uint64_t length) {
    return length <= USER_SPACE_END && start <= USER_SPACE_END - length;
}

static int range_is_free(address_space_t *space, uint64_t start, uint64_t end) {
    memory_region_t *region = region_first_ending_above(space, start);
    return !region || region->range.start >= end;
}

/* A hint must also stay out of the guard gap below a stack (Linux vm_start_gap). */
static int hint_is_free(address_space_t *space, uint64_t start, uint64_t end) {
    memory_region_t *region = region_first_ending_above(space, start);
    return !region || (region->range.start >= end && region->range.start - end >= region->range.guard_below);
}

/* Bytes of [start, end) that are mapped now: a MAP_FIXED replacement does not count them twice. */
static uint64_t mapped_bytes(address_space_t *space, uint64_t start, uint64_t end) {
    uint64_t total = 0;
    for (memory_region_t *region = region_first_ending_above(space, start); region && region->range.start < end;
         region = region_next(region))
        total += minimum(end, region->range.end) - maximum(start, region->range.start);
    return total;
}

/* Highest free gap below the layout's mmap top that fits length (top-down like Linux), O(log n). */
static uint64_t find_free_range(address_space_t *space, uint64_t length) {
    range_gap_request_t request = {
        .length = length, .alignment = USER_PAGE_SIZE, .lowest = USER_MMAP_BOTTOM, .highest = space->layout.mmap_top,
    };
    return range_tree_find_gap(&space->regions, &request);
}

static memory_region_t *region_from_request(const region_request_t *request, uint64_t start, uint64_t length) {
    memory_region_t *region = slab_allocate(&region_cache);
    if (!region) return NULL;
    *region = (memory_region_t){
        .range           = { .start = start, .end = start + length },
        .protection      = request->protection,
        .kind            = request->kind,
        .vnode           = request->vnode,
        .file_offset     = request->file_offset,
        .file_bytes      = request->file_bytes,
        .device_physical = request->device_physical,
        .grows_down      = request->grows_down != 0,
        .write_denied    = request->write_denied != 0,
    };
    if (region->grows_down) region->range.guard_below = USER_STACK_GUARD_GAP;
    region->no_reserve = request->no_reserve && overcommit_memory != OVERCOMMIT_NEVER;
    region->committed = (uint8_t)region_commits(region);
    region_vnode_take(region);
    return region;
}

static int64_t map_held(address_space_t *space, const region_request_t *request) {
    uint64_t length = page_up(request->length);
    if (!length) return -EINVAL;
    uint64_t start = page_down(request->address);
    memory_region_t shape = { .protection = request->protection, .kind = request->kind, .grows_down = request->grows_down != 0,
                              .no_reserve = request->no_reserve && overcommit_memory != OVERCOMMIT_NEVER };
    shape.committed = (uint8_t)region_commits(&shape);
    if (request->fixed) {
        if (start != request->address) return -EINVAL;
        if (!range_is_user(start, length)) return -ENOMEM;
        if (start < USER_MMAP_MINIMUM_ADDRESS) return -EPERM;
        if (!limits_allow(space, &shape, length - mapped_bytes(space, start, start + length))) return -ENOMEM;
        if (!range_is_free(space, start, start + length)) {
            if (request->no_replace) return -EEXIST;
            int result = unmap_held(space, start, length);
            if (result < 0) return result;
        }
    } else if (!limits_allow(space, &shape, length)) {
        return -ENOMEM;
    } else if (start < USER_MMAP_MINIMUM_ADDRESS || !range_is_user(start, length) ||
               !hint_is_free(space, start, start + length)) {
        start = find_free_range(space, length);
        if (!start) return -ENOMEM;
    }
    if (space->lock_future && !within_limit(space->locked_bytes, length, space->limits.locked)) return -EAGAIN;
    memory_region_t *region = region_from_request(request, start, length);
    if (!region) return -ENOMEM;
    region->locked = space->lock_future;
    region_link(space, region);
    regions_merge(space, start, start + length);
    return (int64_t)start;
}

/* mprotect needs [start, end) fully mapped, PROT_WRITE only where the mapping may become writable, and RLIMIT_DATA room. */
static int protection_allowed(address_space_t *space, uint64_t start, uint64_t end, uint32_t protection) {
    uint64_t covered = start, new_data = 0, new_commit = 0;
    for (memory_region_t *region = region_first_ending_above(space, start); covered < end; region = region_next(region)) {
        if (!region || region->range.start > covered) return -ENOMEM;
        if ((protection & PROT_WRITE) && region->write_denied) return -EACCES;
        memory_region_t changed = *region;
        changed.protection = protection;
        uint64_t overlap = minimum(end, region->range.end) - maximum(start, region->range.start);
        if (region_is_data(&changed) && !region_is_data(region)) new_data += overlap;
        if (region_commits(&changed) && !region->committed) new_commit += overlap;
        covered = region->range.end;
    }
    if (new_commit && !commit_allowed(new_commit / USER_PAGE_SIZE)) return -ENOMEM;
    return within_limit(space->data_bytes, new_data, space->limits.data) ? 0 : -ENOMEM;
}

static int protect_held(address_space_t *space, uint64_t start, uint64_t length, uint32_t protection) {
    if (start & (USER_PAGE_SIZE - 1)) return -EINVAL;
    uint64_t end = page_up(start + length);
    if (end < start) return -ENOMEM;
    int result = protection_allowed(space, start, end, protection);
    if (result < 0) return result;
    tlb_gather_t gather;
    gather_begin(&gather, space);
    memory_region_t *region = region_first_ending_above(space, start);
    while (region && region->range.start < end) {
        if (region->range.start < start) {
            if (region_split(space, region, start) < 0) { result = -ENOMEM; break; }
            region = region_next(region);
            continue;
        }
        if (region->range.end > end && region_split(space, region, end) < 0) { result = -ENOMEM; break; }
        region_account(space, region, 0);
        region->protection = protection;
        region->committed |= (uint8_t)region_commits(region);   /* Linux keeps the charge when write access goes away */
        region_account(space, region, 1);
        region_walk_t context = { .gather = &gather, .region = region };
        region_walk(&context, region->range.start, region->range.end, protect_visit);
        region = region_next(region);
    }
    gather_flush(&gather);
    regions_merge(space, start, end);
    return result;
}

/* ── mremap: page table entries move with the region (Linux move_page_tables) ── */

typedef struct {
    tlb_gather_t *gather;
    uint64_t      displacement;   /* destination - source, modulo 2^64 */
} move_walk_t;

static void move_visit(page_table_walk_t *walk, uint64_t *pte, uint64_t address) {
    move_walk_t *move = walk->context;
    uint64_t entry = __atomic_exchange_n(pte, 0, __ATOMIC_ACQ_REL);
    if (swap_pte_is_entry(entry)) {
        uint64_t *target = vmm_get_pte(walk->pagemap, address + move->displacement, 1);
        if (target) *target = entry;
        else swap_free(swap_entry_from_pte(entry));
        return;
    }
    vmm_map_page(walk->pagemap, address + move->displacement, entry & VMM_ADDRESS_MASK, entry & ~VMM_ADDRESS_MASK);
    gather_address(move->gather, address);
}

/* Cuts [start, end) out of the region containing it into a region of its own; NULL when out of memory. */
static memory_region_t *region_isolate(address_space_t *space, uint64_t start, uint64_t end) {
    memory_region_t *region = address_space_find(space, start);
    if (region->range.start < start) {
        if (region_split(space, region, start) < 0) return NULL;
        region = region_next(region);
    }
    if (region->range.end > end && region_split(space, region, end) < 0) return NULL;
    return region;
}

/* Moves [old_address, + old_length) with its pages to destination and gives it new_length. */
static int64_t region_move(address_space_t *space, const remap_request_t *remap, uint64_t destination) {
    uint64_t old_end = remap->old_address + remap->old_length;
    memory_region_t *region = region_isolate(space, remap->old_address, old_end);
    if (!region) return -ENOMEM;
    tlb_gather_t gather;
    gather_begin(&gather, space);
    move_walk_t move = { .gather = &gather, .displacement = destination - remap->old_address };
    vmm_walk_range(&(page_table_walk_t){ .pagemap = space->pagemap, .start = remap->old_address, .end = old_end,
                                         .visit = move_visit, .context = &move, .non_present = 1 });
    gather_flush(&gather);
    region_unlink(space, region);
    region->range.start = destination;
    region->range.end = destination + remap->new_length;
    region_link(space, region);
    regions_merge(space, destination, destination + remap->new_length);
    return (int64_t)destination;
}

/* old_length 0: a second mapping of the same shared pages at destination. */
static int64_t region_copy(address_space_t *space, const remap_request_t *remap, uint64_t destination) {
    memory_region_t *source = address_space_find(space, remap->old_address);
    if (!source) return -EFAULT;
    memory_region_t *copy = region_duplicate(source);
    if (!copy) return -ENOMEM;
    backing_advance(copy, remap->old_address - source->range.start);
    copy->range.start = destination;
    copy->range.end = destination + remap->new_length;
    if (!limits_allow(space, copy, remap->new_length)) {
        region_free(copy);
        return -ENOMEM;
    }
    region_link(space, copy);
    regions_merge(space, destination, destination + remap->new_length);
    return (int64_t)destination;
}

/* MREMAP_FIXED: frees the destination; the two ranges must not overlap. */
static int fixed_destination_prepare(address_space_t *space, const remap_request_t *remap) {
    uint64_t destination = remap->new_address;
    if ((destination & (USER_PAGE_SIZE - 1)) || !range_is_user(destination, remap->new_length)) return -EINVAL;
    if (destination < USER_MMAP_MINIMUM_ADDRESS) return -EPERM;
    if (destination < remap->old_address + remap->old_length && remap->old_address < destination + remap->new_length)
        return -EINVAL;
    return unmap_held(space, destination, remap->new_length);
}

static int64_t remap_fixed(address_space_t *space, remap_request_t *remap) {
    int prepared = fixed_destination_prepare(space, remap);
    if (prepared < 0) return prepared;
    if (remap->old_length > remap->new_length) {
        unmap_held(space, remap->old_address + remap->new_length, remap->old_length - remap->new_length);
        remap->old_length = remap->new_length;
    }
    return remap->old_length ? region_move(space, remap, remap->new_address) : region_copy(space, remap, remap->new_address);
}

static int64_t remap_copy(address_space_t *space, remap_request_t *remap, const memory_region_t *region) {
    if (region->kind != REGION_FILE_SHARED && region->kind != REGION_DEVICE) return -EINVAL;
    if (region->kind == REGION_DEVICE && remap->new_length > region->range.end - remap->old_address) return -EFAULT;
    if (remap->fixed) return remap_fixed(space, remap);
    uint64_t destination = find_free_range(space, remap->new_length);
    return destination ? region_copy(space, remap, destination) : -ENOMEM;
}

static int grow_in_place(address_space_t *space, memory_region_t *region, uint64_t new_end) {
    if (!range_is_free(space, region->range.end, new_end)) return 0;
    uint64_t start = region->range.start;
    region_set_bounds(space, region, start, new_end);
    regions_merge(space, start, new_end);
    return 1;
}

static int64_t remap_held(address_space_t *space, const remap_request_t *request) {
    remap_request_t remap = *request;
    remap.old_length = page_up(request->old_length);
    remap.new_length = page_up(request->new_length);
    if (!remap.new_length || remap.new_length > USER_SPACE_END || remap.old_length < request->old_length) return -EINVAL;
    memory_region_t *region = address_space_find(space, remap.old_address);
    if (!region || remap.old_length > region->range.end - remap.old_address) return -EFAULT;
    if (!remap.old_length) return remap.may_move ? remap_copy(space, &remap, region) : -EINVAL;
    if (region->kind == REGION_DEVICE && remap.new_length > remap.old_length) return -EFAULT;   /* Linux VM_DONTEXPAND */
    if (remap.new_length > remap.old_length && !limits_allow(space, region, remap.new_length - remap.old_length))
        return -ENOMEM;
    if (remap.fixed) return remap_fixed(space, &remap);
    uint64_t old_end = remap.old_address + remap.old_length;
    if (remap.new_length <= remap.old_length) {
        if (remap.new_length < remap.old_length) unmap_held(space, remap.old_address + remap.new_length,
                                                                     remap.old_length - remap.new_length);
        return (int64_t)remap.old_address;
    }
    uint64_t new_end = remap.old_address + remap.new_length;
    if (old_end == region->range.end && new_end <= USER_SPACE_END && grow_in_place(space, region, new_end))
        return (int64_t)remap.old_address;
    if (!remap.may_move) return -ENOMEM;
    uint64_t destination = find_free_range(space, remap.new_length);
    return destination ? region_move(space, &remap, destination) : -ENOMEM;
}

/* ── Demand paging (docs/kernel/memory.md, "Address-space lock") ──────── */

#define FAULT_MUST_WAIT         (-1)   /* a file, swap or low-memory fault: done again by a fault that may sleep */
#define FAULT_NO_REGION         (-2)   /* nothing mapped there: a stack may grow down to it */

/* One fault, under the space lock (shared or exclusive), so the region stays as it is. */
typedef struct {
    address_space_t *space;
    memory_region_t *region;
    uint64_t         page_address;
    uint8_t          write;
    uint8_t          may_wait;   /* the fault may sleep, reclaim and read files */
} fault_context_t;

static int fault_without_memory(const fault_context_t *fault) {
    return fault->may_wait ? SEGV_MAPERR : FAULT_MUST_WAIT;
}

/* Page behind the faulting address and its PTE software bits; see docs/kernel/memory.md ("User memory"). */
static int region_fill_page(const fault_context_t *fault, uint64_t *physical_out, uint64_t *software_bits) {
    const memory_region_t *region = fault->region;
    uint64_t offset = fault->page_address - region->range.start;
    vnode_ops_t *operations = region->vnode ? region->vnode->ops : NULL;
    *software_bits = VMM_OWNED_PAGE;
    if (region->kind == REGION_DEVICE) {
        *physical_out = region->device_physical + offset;
        if (!pmm_page_reference(*physical_out)) *software_bits = 0;
        return 0;
    }
    if (region->kind == REGION_FILE_SHARED && operations && operations->page) {
        int kernel = vfs_operation_begin(region->vnode);
        uint64_t physical = operations->page(region->vnode, (region->file_offset + offset) / USER_PAGE_SIZE);
        vfs_operation_end(kernel);
        if (!physical) return -ENOMEM;
        *physical_out = physical & VMM_ADDRESS_MASK;
        *software_bits |= physical & PTE_MEMORY_TYPE_BITS;
        return 0;
    }
    uint64_t file_position = region->file_offset + offset;
    if (region->kind == REGION_FILE_PRIVATE && !fault->write && operations && operations->read_page &&
        offset + USER_PAGE_SIZE <= region->file_bytes && !(file_position & (USER_PAGE_SIZE - 1))) {
        int kernel = vfs_operation_begin(region->vnode);
        uint64_t physical = operations->read_page(region->vnode, file_position / USER_PAGE_SIZE);
        vfs_operation_end(kernel);
        if (physical) {
            *physical_out = physical;
            *software_bits = PTE_COPY_ON_WRITE | (pmm_page_references(physical) ? VMM_OWNED_PAGE : 0);
            return 0;
        }
    }
    uint8_t *page = zeroed_page(physical_out, fault->may_wait);
    if (!page) return -ENOMEM;
    if (region->kind != REGION_ANONYMOUS && offset < region->file_bytes) {
        uint64_t bytes = region->file_bytes - offset;
        if (bytes > USER_PAGE_SIZE) bytes = USER_PAGE_SIZE;
        vfs_read(region->vnode, page, region->file_offset + offset, bytes);
    }
    return 0;
}

/* An absent page: anonymous and device memory need no sleep, file pages may. Another thread may map it first. */
static int fill_absent_page(const fault_context_t *fault, uint64_t *pte, uint64_t absent) {
    region_kind_t kind = fault->region->kind;
    if (!fault->may_wait && kind != REGION_ANONYMOUS && kind != REGION_DEVICE) return FAULT_MUST_WAIT;
    uint64_t physical, software_bits;
    if (region_fill_page(fault, &physical, &software_bits) < 0) return fault_without_memory(fault);
    uint64_t entry = (physical & VMM_ADDRESS_MASK) | pte_with_protection(software_bits, fault->region->protection);
    if (!pte_replace(pte, absent, entry) && (software_bits & VMM_OWNED_PAGE)) pmm_free((void *)physical);
    return 0;
}

/* Gives the space its own copy of a copy-on-write page, or just makes it writable when no one else holds it. */
static int copy_on_write_break(const fault_context_t *fault, uint64_t *pte, uint64_t entry) {
    uint64_t physical = entry & VMM_ADDRESS_MASK, copy = physical;
    if (!(entry & VMM_OWNED_PAGE) || pmm_page_references(physical) > 1) {
        void *page = new_page(&copy, fault->may_wait);
        if (!page) return fault_without_memory(fault);
        memory_copy(page, phys_to_virt(physical), USER_PAGE_SIZE);
    }
    uint64_t updated = copy | VMM_OWNED_PAGE | protection_to_pte_flags(fault->region->protection);
    if (!pte_replace(pte, entry, updated)) {   /* changed meanwhile: the instruction runs again and faults if it must */
        if (copy != physical) pmm_free((void *)copy);
        return 0;
    }
    flush_page(fault->space, fault->page_address);
    if (copy != physical && (entry & VMM_OWNED_PAGE)) pmm_free((void *)physical);   /* no CPU can reach it any more */
    return 0;
}

/* Linux expand_downwards: within RLIMIT_STACK and RLIMIT_AS, and never into the guard gap above an accessible mapping. */
static memory_region_t *grow_stack_region(address_space_t *space, uint64_t address) {
    memory_region_t *region = region_first_ending_above(space, address);
    uint64_t new_start = page_down(address);
    if (!region || !region->grows_down || new_start < USER_MMAP_MINIMUM_ADDRESS) return NULL;
    if (!within_limit(0, region->range.end - new_start, space->limits.stack)) return NULL;
    if (!limits_allow(space, region, region->range.start - new_start)) return NULL;
    memory_region_t *below = region_of(region->range.previous);
    if (below && (below->protection & (PROT_READ | PROT_WRITE | PROT_EXEC)) &&
        below->range.end + USER_STACK_GUARD_GAP > new_start)
        return NULL;
    region_set_bounds(space, region, new_start, region->range.end);
    return region;
}

/* A swapped-out page comes back as a private page of this PTE; swap_in may sleep, so the PTE is looked up again. */
static int swap_fault(const fault_context_t *fault, uint64_t swapped) {
    uint64_t physical = swap_in(swap_entry_from_pte(swapped));
    uint64_t *pte = vmm_get_pte(fault->space->pagemap, fault->page_address, 0);
    if (!physical) return pte && *pte != swapped ? 0 : SEGV_MAPERR;   /* another thread swapped it in meanwhile */
    uint64_t entry = physical | pte_with_protection(VMM_OWNED_PAGE | VMM_DIRTY, fault->region->protection);
    __atomic_fetch_add(&fault->space->swap_in_count, 1, __ATOMIC_RELAXED);
    if (!pte || !pte_replace(pte, swapped, entry)) {
        pmm_free((void *)physical);
        return 0;
    }
    swap_free(swap_entry_from_pte(swapped));
    return 0;
}

/* A present page: copy-on-write on a write, else a stale TLB entry or protection the PTE does not show yet. */
static int present_page_fault(const fault_context_t *fault, uint64_t *pte, uint64_t entry) {
    if (fault->write && (entry & PTE_COPY_ON_WRITE)) return copy_on_write_break(fault, pte, entry);
    uint64_t updated = pte_with_protection(entry, fault->region->protection);
    if (updated == entry || pte_replace(pte, entry, updated)) flush_page(fault->space, fault->page_address);
    return 0;
}

static int fault_access_error(const memory_region_t *region, const page_fault_t *request) {
    uint32_t protection = region->protection;
    if (!(protection & (PROT_READ | PROT_WRITE | PROT_EXEC))) return SEGV_ACCERR;
    if (request->write && !(protection & PROT_WRITE)) return SEGV_ACCERR;
    if (request->instruction_fetch && !(protection & PROT_EXEC)) return SEGV_ACCERR;
    return 0;
}

/* Marks (or with NULL clears) the space whose lock the calling thread holds while a fault may reclaim. */
static void space_faulting_set(address_space_t *space) {
    linux_thread_t *thread = linux_current_thread();
    if (thread) thread->space_faulting = space;
}

/* The caller holds the space lock; 0, SEGV_ACCERR, SEGV_MAPERR, FAULT_NO_REGION or FAULT_MUST_WAIT. */
static int region_fault(address_space_t *space, const page_fault_t *request, int may_wait) {
    memory_region_t *region = address_space_find(space, request->address);
    if (!region) return FAULT_NO_REGION;
    int denied = fault_access_error(region, request);
    if (denied) return denied;
    fault_context_t fault = { .space = space, .region = region, .page_address = page_down(request->address),
                              .write = request->write, .may_wait = (uint8_t)may_wait };
    uint64_t *pte = vmm_try_create_pte(space->pagemap, fault.page_address);
    if (!pte) return fault_without_memory(&fault);
    uint64_t entry = __atomic_load_n(pte, __ATOMIC_ACQUIRE);
    if (swap_pte_is_entry(entry)) return may_wait ? swap_fault(&fault, entry) : FAULT_MUST_WAIT;
    if (entry & VMM_PRESENT) return present_page_fault(&fault, pte, entry);
    return fill_absent_page(&fault, pte, entry);
}

static int fault_in_region(address_space_t *space, const page_fault_t *request, int may_wait) {
    if (!may_wait) return region_fault(space, request, 0);
    space_faulting_set(space);
    int result = region_fault(space, request, 1);
    space_faulting_set(NULL);
    return result;
}

/* The caller holds the space exclusively (mlock, the kernel writing into a space, pinning); the fault may sleep. */
static int fault_held(address_space_t *space, uint64_t address, int write) {
    page_fault_t request = { .address = address, .write = (uint8_t)write };
    if (!address_space_find(space, address) && !grow_stack_region(space, address)) return SEGV_MAPERR;
    return fault_in_region(space, &request, 1);
}

void address_space_exclusive_acquire(address_space_t *space) { exclusive_begin(space); }
void address_space_exclusive_release(address_space_t *space) { exclusive_end(space); }
void address_space_shared_acquire(address_space_t *space) { shared_acquire(space, 0); }
void address_space_shared_release(address_space_t *space) { read_write_lock_read_release(&space->lock); }

int address_space_fault_without_waiting(address_space_t *space, const page_fault_t *fault) {
    if (!shared_acquire(space, 1)) return 0;
    int result = fault_in_region(space, fault, 0);
    read_write_lock_read_release(&space->lock);
    return result == 0;
}

/* A fault below every region may grow a stack, which changes the region tree: that part runs exclusively. */
int address_space_handle_fault(address_space_t *space, const page_fault_t *fault) {
    shared_acquire(space, 0);
    int result = fault_in_region(space, fault, 1);
    read_write_lock_read_release(&space->lock);
    if (result != FAULT_NO_REGION) return result;
    exclusive_begin(space);
    result = fault_held(space, fault->address, fault->write);
    exclusive_end(space);
    return result;
}

typedef struct {
    uint32_t area;
    uint64_t address, pte;
} swap_find_t;

static void swap_find_visit(page_table_walk_t *walk, uint64_t *pte, uint64_t address) {
    swap_find_t *find = walk->context;
    if (!swap_pte_is_entry(*pte) || SWAP_ENTRY_AREA(swap_entry_from_pte(*pte)) != find->area) return;
    find->address = address;
    find->pte = *pte;
    walk->stopped = 1;
}

/* swapoff: finds the next entry of the area, then swaps it in outside the walk, because swap-in may sleep. */
static int swap_in_area_shared(address_space_t *space, uint32_t area) {
    for (uint64_t address = 0; address < USER_SPACE_END; address += USER_PAGE_SIZE) {
        swap_find_t find = { .area = area };
        page_table_walk_t walk = { .pagemap = space->pagemap, .start = address, .end = USER_SPACE_END,
                                   .visit = swap_find_visit, .context = &find, .non_present = 1 };
        vmm_walk_range(&walk);
        if (!walk.stopped) return 0;
        address = find.address;
        fault_context_t fault = { .space = space, .region = address_space_find(space, address), .page_address = address,
                                  .write = 0, .may_wait = 1 };
        if (!fault.region || swap_fault(&fault, find.pte) != 0) return -ENOMEM;
    }
    return 0;
}

/* A page the kernel may write: present and writable, or made so by the fault path, which checks PROT_WRITE. */
static int write_held(address_space_t *space, uint64_t address, const void *data, uint64_t length) {
    const uint8_t *source = data;
    while (length) {
        uint64_t page_address = page_down(address);
        uint64_t *pte = vmm_get_pte(space->pagemap, page_address, 0);
        if (!pte || (*pte & (VMM_PRESENT | VMM_WRITABLE)) != (VMM_PRESENT | VMM_WRITABLE)) {
            if (fault_held(space, address, 1) != 0) return -EFAULT;
            pte = vmm_get_pte(space->pagemap, page_address, 0);
        }
        uint64_t in_page = address - page_address;
        uint64_t chunk = USER_PAGE_SIZE - in_page;
        if (chunk > length) chunk = length;
        memory_copy((uint8_t *)phys_to_virt(*pte & VMM_ADDRESS_MASK) + in_page, source, chunk);
        source += chunk; address += chunk; length -= chunk;
    }
    return 0;
}

static uint64_t read_held(address_space_t *space, uint64_t address, void *buffer, uint64_t length) {
    uint8_t *destination = buffer;
    uint64_t done = 0;
    while (done < length && address + done < USER_SPACE_END) {
        uint64_t current = address + done;
        uint64_t *pte = vmm_get_pte(space->pagemap, page_down(current), 0);
        if (!pte || !(*pte & VMM_PRESENT)) break;
        uint64_t in_page = current - page_down(current);
        uint64_t chunk = minimum(USER_PAGE_SIZE - in_page, length - done);
        memory_copy(destination + done, (const uint8_t *)phys_to_virt(*pte & VMM_ADDRESS_MASK) + in_page, chunk);
        done += chunk;
    }
    return done;
}

/* Pinned bytes count like mlocked ones against RLIMIT_MEMLOCK (Linux io_account_mem). */
int address_space_pin_allowed(address_space_t *space, uint64_t pinned_bytes) {
    return within_limit(space->locked_bytes, pinned_bytes, space->limits.locked) ? 0 : -ENOMEM;
}

/* Linux pin_user_pages(FOLL_WRITE | FOLL_LONGTERM): the pages are made present and private-writable, then held until pmm_page_unpin. */
static int pin_held(address_space_t *space, uint64_t address, uint64_t page_count, uint64_t *physical) {
    uint64_t first = page_down(address);
    for (uint64_t index = 0; index < page_count; index++) {
        uint64_t page_address = first + index * USER_PAGE_SIZE;
        uint64_t *pte = vmm_get_pte(space->pagemap, page_address, 0);
        if (!pte || (*pte & (VMM_PRESENT | VMM_WRITABLE)) != (VMM_PRESENT | VMM_WRITABLE)) {
            if (fault_held(space, page_address, 1) != 0) { address_space_unpin(physical, index); return -EFAULT; }
            pte = vmm_get_pte(space->pagemap, page_address, 0);
        }
        physical[index] = *pte & VMM_ADDRESS_MASK;
        if (!pmm_page_pin(physical[index])) { address_space_unpin(physical, index); return -ENOMEM; }
    }
    return 0;
}

void address_space_unpin(const uint64_t *physical, uint64_t page_count) {
    for (uint64_t index = 0; index < page_count; index++) pmm_page_unpin(physical[index]);
}

/* ── fork and teardown ───────────────────────────────────────────────── */

typedef struct {
    const memory_region_t *region;
    pagemap_t             *target;
} clone_walk_t;

/* A pinned page stays with the parent (the device or ring writes to it): the child gets a copy (Linux page_needs_cow_for_dma). */
static int pinned_page_copy(const clone_walk_t *clone, uint64_t pte, uint64_t address) {
    uint64_t copy;
    void *page = new_page(&copy, 1);
    if (!page) return 0;
    memory_copy(page, phys_to_virt(pte & VMM_ADDRESS_MASK), USER_PAGE_SIZE);
    vmm_map_page(clone->target, address, copy, (pte & ~VMM_ADDRESS_MASK) | VMM_OWNED_PAGE);
    return 1;
}

static void clone_visit(page_table_walk_t *walk, uint64_t *pte, uint64_t address) {
    clone_walk_t *clone = walk->context;
    if (swap_pte_is_entry(*pte)) {   /* the child refers to the same slot; each side swaps in its own copy */
        uint64_t *target = vmm_get_pte(clone->target, address, 1);
        if (!target) return;
        swap_duplicate(swap_entry_from_pte(*pte));
        *target = *pte;
        return;
    }
    uint64_t physical = *pte & VMM_ADDRESS_MASK;
    int private_region = clone->region->kind == REGION_ANONYMOUS || clone->region->kind == REGION_FILE_PRIVATE;
    if (private_region && (*pte & VMM_OWNED_PAGE) && pmm_page_pinned(physical) && pinned_page_copy(clone, *pte, address)) return;
    if (*pte & VMM_OWNED_PAGE) pmm_page_reference(physical);
    if (private_region) *pte = (*pte | PTE_COPY_ON_WRITE) & ~VMM_WRITABLE;
    vmm_map_page(clone->target, address, physical, *pte & ~VMM_ADDRESS_MASK);
}

/* The source is held exclusively: its threads must not fault while their pages turn copy-on-write. */
static address_space_t *clone_held(address_space_t *source, pagemap_t *target_pagemap) {
    address_space_t *copy = address_space_create(target_pagemap);
    if (!copy) return NULL;
    copy->brk_start = source->brk_start;
    copy->brk_end   = source->brk_end;
    copy->vdso_image = source->vdso_image;
    copy->layout    = source->layout;
    copy->limits    = source->limits;
    for (memory_region_t *region = region_of(source->regions.first); region; region = region_next(region)) {
        int commit_refused = region->committed && !commit_allowed(region_length(region) / USER_PAGE_SIZE);
        memory_region_t *duplicate = commit_refused ? NULL : region_duplicate(region);   /* Linux dup_mmap charges the child */
        if (!duplicate) {
            flush_all(source);
            address_space_release(copy);
            return NULL;
        }
        duplicate->locked = 0;   /* mlock is not inherited (Linux clears VM_LOCKED in the child) */
        region_link(copy, duplicate);
        clone_walk_t clone = { .region = region, .target = target_pagemap };
        vmm_walk_range(&(page_table_walk_t){ .pagemap = source->pagemap, .start = region->range.start,
                                             .end = region->range.end, .visit = clone_visit, .context = &clone,
                                             .non_present = 1 });
    }
    flush_all(source);
    return copy;
}

address_space_t *address_space_clone(address_space_t *source, pagemap_t *target_pagemap) {
    exclusive_begin(source);
    address_space_t *copy = clone_held(source, target_pagemap);
    exclusive_end(source);
    return copy;
}

void address_space_retain(address_space_t *space) { __atomic_add_fetch(&space->reference_count, 1, __ATOMIC_RELAXED); }

int address_space_shared_by_others(const address_space_t *space) {
    return __atomic_load_n(&space->reference_count, __ATOMIC_ACQUIRE) > 1;
}

void address_space_release(address_space_t *space) {
    if (__atomic_sub_fetch(&space->reference_count, 1, __ATOMIC_ACQ_REL) > 0) return;
    tlb_gather_t gather;
    gather_begin(&gather, space);
    for (memory_region_t *region = region_of(space->regions.first); region; region = region_next(region))
        region_zap(&gather, region, region->range.start, region->range.end);
    gather_flush(&gather);
    for (memory_region_t *region = region_of(space->regions.first); region; ) {
        memory_region_t *next = region_next(region);
        region_free(region);
        region = next;
    }
    vmm_release_user_pagemap(space->pagemap);
    commit_add(-(int64_t)(space->committed_bytes / USER_PAGE_SIZE));
    kfree(space);
}

/* ── Entry points that change the region tree or write into a space: exclusive, so no fault runs meanwhile ── */

int address_space_unmap(address_space_t *space, uint64_t start, uint64_t length) {
    exclusive_begin(space);
    int result = unmap_held(space, start, length);
    exclusive_end(space);
    return result;
}

int address_space_discard(address_space_t *space, uint64_t start, uint64_t end) {
    exclusive_begin(space);
    int result = discard_held(space, start, end);
    exclusive_end(space);
    return result;
}

int address_space_lazy_free(address_space_t *space, uint64_t start, uint64_t end) {
    exclusive_begin(space);
    int result = lazy_free_held(space, start, end);
    exclusive_end(space);
    return result;
}

int address_space_lock(address_space_t *space, uint64_t start, uint64_t end, lock_mode_t mode) {
    exclusive_begin(space);
    int result = memory_lock_held(space, start, end, mode);
    exclusive_end(space);
    return result;
}

int address_space_lock_all(address_space_t *space, lock_mode_t mode, int current, int future) {
    exclusive_begin(space);
    int result = memory_lock_all_held(space, mode, current, future);
    exclusive_end(space);
    return result;
}

/* The claim keeps F_SEAL_WRITE out until the new region holds its own count (Linux mmap_region). */
int64_t address_space_map(address_space_t *space, const region_request_t *request) {
    int writable = request->vnode && request->kind == REGION_FILE_SHARED && !request->write_denied;
    if (writable && !vnode_writable_mapping_claim(request->vnode)) return -EPERM;
    exclusive_begin(space);
    int64_t result = map_held(space, request);
    exclusive_end(space);
    if (writable) vnode_writable_mapping_release(request->vnode);
    return result;
}

static uint64_t break_set_held(address_space_t *space, uint64_t requested) {
    if (requested < space->brk_start || requested > space->brk_start + BRK_LIMIT) return space->brk_end;
    uint64_t old_top = page_up(space->brk_end);
    uint64_t new_top = page_up(requested);
    if (new_top > old_top) {
        region_request_t request = {
            .address = old_top, .length = new_top - old_top, .protection = PROT_READ | PROT_WRITE,
            .kind = REGION_ANONYMOUS, .fixed = 1, .no_replace = 1,
        };
        if (map_held(space, &request) < 0) return space->brk_end;
    } else if (new_top < old_top) {
        unmap_held(space, new_top, old_top - new_top);
    }
    space->brk_end = requested;
    return requested;
}

uint64_t address_space_set_break(address_space_t *space, uint64_t requested) {
    exclusive_begin(space);
    uint64_t result = break_set_held(space, requested);
    exclusive_end(space);
    return result;
}

int address_space_protect(address_space_t *space, uint64_t start, uint64_t length, uint32_t protection) {
    exclusive_begin(space);
    int result = protect_held(space, start, length, protection);
    exclusive_end(space);
    return result;
}

int64_t address_space_remap(address_space_t *space, const remap_request_t *request) {
    exclusive_begin(space);
    int64_t result = remap_held(space, request);
    exclusive_end(space);
    return result;
}

int address_space_write(address_space_t *space, uint64_t address, const void *data, uint64_t length) {
    exclusive_begin(space);
    int result = write_held(space, address, data, length);
    exclusive_end(space);
    return result;
}

/* Exclusive too: a copy-on-write fault in another thread could free a page between the PTE read and the copy. */
uint64_t address_space_read(address_space_t *space, uint64_t address, void *buffer, uint64_t length) {
    exclusive_begin(space);
    uint64_t result = read_held(space, address, buffer, length);
    exclusive_end(space);
    return result;
}

int address_space_pin(address_space_t *space, uint64_t address, uint64_t page_count, uint64_t *physical) {
    exclusive_begin(space);
    int result = pin_held(space, address, page_count, physical);
    exclusive_end(space);
    return result;
}

/* Swap-in changes PTEs like a fault does, so the shared lock is enough. */
int address_space_swap_in_area(address_space_t *space, uint32_t area) {
    read_write_lock_read(&space->lock);
    space_faulting_set(space);
    int result = swap_in_area_shared(space, area);
    space_faulting_set(NULL);
    read_write_lock_read_release(&space->lock);
    return result;
}

