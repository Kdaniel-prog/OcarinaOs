/* kernel/mm/physical/pmm.c — binary buddy allocator for physical pages, with reference counts and accounting tags (see docs/kernel/memory.md). */
#include "pmm.h"
#include "hal/platform/serial.h"
#include "core/panic/panic.h"
#include "hal/cpu/spinlock.h"
#include "page_owner.h"

#define PAGE_SIZE      4096ULL
#define ORDER_COUNT    19          /* blocks of 1 page up to 2^18 pages (1 GiB) */
#define FRAME_RESERVED 0x01        /* not RAM, or RAM the PMM does not manage */
#define FRAME_FREE     0x02        /* first page of a free block of 2^order pages */
#define FRAME_BLOCK_HEAD 0x04      /* first page of a pmm_allocate_block run */
#define FRAME_BLOCK_TAIL 0x08      /* later page of that run */
#define DMA32_PAGE_LIMIT (0x100000000ULL / PAGE_SIZE)   /* first page above the 32-bit DMA zone */
#define REAL_MODE_PAGE_LIMIT (0x100000ULL / PAGE_SIZE)  /* first page a real-mode CPU cannot reach */

/* Memory zones (Linux ZONE_DMA32 and ZONE_NORMAL); see docs/kernel/memory.md. */
typedef enum { ZONE_DMA32, ZONE_NORMAL, ZONE_COUNT } zone_t;

typedef struct {
    uint32_t reference_count;      /* 0 = free or reserved */
    uint32_t owner;                /* memory cgroup the page is charged to (page_owner.h), 0 = none */
    uint8_t  tag;                  /* memory_tag_t charged while allocated */
    uint8_t  order;                /* order of the free block this page heads */
    uint8_t  flags;
    uint8_t  pin_count;            /* long-term pins, each also a reference (pmm_page_pin) */
} page_frame_t;

/* Free blocks are linked through their own first page (HHDM address). */
typedef struct free_block {
    struct free_block *next;
    struct free_block *previous;
} free_block_t;

static spinlock_t    pmm_lock = SPINLOCK_INITIALIZER;
static page_frame_t *frames;
static uint64_t      frame_count;
static uint64_t      hhdm_base;
static free_block_t *free_lists[ZONE_COUNT][ORDER_COUNT];
static uint64_t      usable_pages;
static uint64_t      free_pages;
static uint64_t      tag_pages[MEMORY_TAG_COUNT];

static free_block_t *block_of(uint64_t page)  { return (free_block_t *)(hhdm_base + page * PAGE_SIZE); }
static uint64_t page_of(const free_block_t *block) { return ((uint64_t)block - hhdm_base) / PAGE_SIZE; }

/* A 4 GiB boundary is aligned for every order, so a block and its buddy always share a zone. */
static zone_t zone_of(uint64_t page) { return page < DMA32_PAGE_LIMIT ? ZONE_DMA32 : ZONE_NORMAL; }

static void free_list_insert(uint64_t page, int order) {
    free_block_t **head = &free_lists[zone_of(page)][order];
    free_block_t *block = block_of(page);
    block->previous = NULL;
    block->next = *head;
    if (block->next) block->next->previous = block;
    *head = block;
    frames[page].flags = FRAME_FREE;
    frames[page].order = (uint8_t)order;
}

static void free_list_remove(uint64_t page, int order) {
    free_block_t *block = block_of(page);
    if (block->previous) block->previous->next = block->next;
    else free_lists[zone_of(page)][order] = block->next;
    if (block->next) block->next->previous = block->previous;
    frames[page].flags = 0;
}

/* Merges the block with its buddy while the buddy is a free block of the same order: O(log n). */
static void block_free(uint64_t page, int order) {
    while (order < ORDER_COUNT - 1) {
        uint64_t buddy = page ^ (1ULL << order);
        if (buddy + (1ULL << order) > frame_count) break;
        if (frames[buddy].flags != FRAME_FREE || frames[buddy].order != order) break;
        free_list_remove(buddy, order);
        if (buddy < page) page = buddy;
        order++;
    }
    free_list_insert(page, order);
}

/* Takes the smallest free block of at least 2^order pages in zone and splits off the unused halves: O(log n). */
static int64_t block_allocate_in_zone(int order, zone_t zone) {
    int found = order;
    while (found < ORDER_COUNT && !free_lists[zone][found]) found++;
    if (found == ORDER_COUNT) return -1;
    uint64_t page = page_of(free_lists[zone][found]);
    free_list_remove(page, found);
    while (found > order) {
        found--;
        free_list_insert(page + (1ULL << found), found);
    }
    return (int64_t)page;
}

/* Highest zone first, so memory below 4 GiB stays free for 32-bit DMA devices as long as possible. */
static int64_t block_allocate(int order, zone_t highest_zone) {
    for (int zone = (int)highest_zone; zone >= 0; zone--) {
        int64_t page = block_allocate_in_zone(order, (zone_t)zone);
        if (page >= 0) return page;
    }
    return -1;
}

static void pages_take(uint64_t first, uint64_t count, memory_tag_t tag) {
    for (uint64_t page = first; page < first + count; page++) {
        frames[page].reference_count = 1;
        frames[page].owner = PAGE_OWNER_NONE;
        frames[page].tag = (uint8_t)tag;
        frames[page].flags = 0;
    }
    tag_pages[tag] += count;
    free_pages -= count;
}

static int order_for(uint64_t page_count) {
    int order = 0;
    while ((1ULL << order) < page_count) order++;
    return order;
}

/* Hands [first, end) to the buddy lists as the largest aligned blocks that fit. */
static void range_free(uint64_t first, uint64_t end) {
    while (first < end) {
        int order = 0;
        while (order + 1 < ORDER_COUNT && !(first & ((1ULL << (order + 1)) - 1)) && first + (1ULL << (order + 1)) <= end)
            order++;
        free_list_insert(first, order);
        free_pages += 1ULL << order;
        first += 1ULL << order;
    }
}

typedef struct {
    uint64_t first;
    uint64_t end;
} page_range_t;

static page_range_t reserved_range;   /* pages kept from the allocator (pstore's ramoops region) */
static uint64_t     real_mode_page;   /* never handed out: the real-mode trampoline (docs/drivers/sleep.md) */

void pmm_reserve_before_init(uint64_t base, uint64_t length) {
    reserved_range = (page_range_t){ base / PAGE_SIZE, (base + length + PAGE_SIZE - 1) / PAGE_SIZE };
}

/* Frees [first, end) except the holes (the frame table, the reserved range). */
static void range_free_outside(uint64_t first, uint64_t end, const page_range_t *holes, int hole_count) {
    if (first >= end) return;
    if (hole_count == 0) { range_free(first, end); return; }
    uint64_t hole_first = holes->first > first ? holes->first : first;
    uint64_t hole_end = holes->end < end ? holes->end : end;
    if (hole_first >= hole_end) { range_free_outside(first, end, holes + 1, hole_count - 1); return; }
    range_free_outside(first, hole_first, holes + 1, hole_count - 1);
    range_free_outside(hole_end, end, holes + 1, hole_count - 1);
}

/* First page of a usable run of page_count pages that misses the reserved range; 0 when there is none. */
static uint64_t frame_table_location(struct limine_memmap_response *memmap, uint64_t page_count) {
    for (uint64_t index = 0; index < memmap->entry_count; index++) {
        struct limine_memmap_entry *entry = memmap->entries[index];
        if (entry->type != LIMINE_MEMMAP_USABLE || !entry->base) continue;
        uint64_t first = (entry->base + PAGE_SIZE - 1) / PAGE_SIZE, end = (entry->base + entry->length) / PAGE_SIZE;
        if (first < reserved_range.end && first + page_count > reserved_range.first) first = reserved_range.end;
        if (first + page_count <= end) return first;
    }
    return 0;
}

static int page_in_holes(uint64_t page, const page_range_t *holes, int hole_count) {
    for (int index = 0; index < hole_count; index++)
        if (page >= holes[index].first && page < holes[index].end) return 1;
    return 0;
}

/* Like Linux reserve_real_mode: the highest usable page below 1 MiB outside the holes; 0 when there is none. */
static uint64_t real_mode_page_location(struct limine_memmap_response *memmap, const page_range_t *holes, int hole_count) {
    uint64_t found = 0;
    for (uint64_t index = 0; index < memmap->entry_count; index++) {
        struct limine_memmap_entry *entry = memmap->entries[index];
        if (entry->type != LIMINE_MEMMAP_USABLE) continue;
        uint64_t first = (entry->base + PAGE_SIZE - 1) / PAGE_SIZE, end = (entry->base + entry->length) / PAGE_SIZE;
        if (first == 0) first = 1;
        if (end > REAL_MODE_PAGE_LIMIT) end = REAL_MODE_PAGE_LIMIT;
        for (uint64_t page = end; page > first && page - 1 > found; page--)
            if (!page_in_holes(page - 1, holes, hole_count)) { found = page - 1; break; }
    }
    return found;
}

uint64_t pmm_real_mode_page(void) { return real_mode_page * PAGE_SIZE; }

void pmm_init(struct limine_memmap_response *memmap, uint64_t hhdm_offset) {
    hhdm_base = hhdm_offset;
    uint64_t highest = 0;
    for (uint64_t index = 0; index < memmap->entry_count; index++) {
        struct limine_memmap_entry *entry = memmap->entries[index];
        if (entry->type == LIMINE_MEMMAP_USABLE && entry->base + entry->length > highest)
            highest = entry->base + entry->length;
    }
    frame_count = highest / PAGE_SIZE;
    uint64_t metadata_pages = (frame_count * sizeof(page_frame_t) + PAGE_SIZE - 1) / PAGE_SIZE;
    uint64_t metadata_first = frame_table_location(memmap, metadata_pages);
    if (!metadata_first) {
        kernel_panic("no usable memory region for the page frame table");
    }
    frames = (page_frame_t *)(hhdm_offset + metadata_first * PAGE_SIZE);
    for (uint64_t page = 0; page < frame_count; page++) frames[page] = (page_frame_t){ .flags = FRAME_RESERVED };

    page_range_t holes[] = { { metadata_first, metadata_first + metadata_pages }, reserved_range, { 0, 0 } };
    real_mode_page = real_mode_page_location(memmap, holes, 2);
    if (real_mode_page) holes[2] = (page_range_t){ real_mode_page, real_mode_page + 1 };
    for (uint64_t index = 0; index < memmap->entry_count; index++) {
        struct limine_memmap_entry *entry = memmap->entries[index];
        if (entry->type != LIMINE_MEMMAP_USABLE) continue;
        uint64_t first = (entry->base + PAGE_SIZE - 1) / PAGE_SIZE, end = (entry->base + entry->length) / PAGE_SIZE;
        if (first == 0) first = 1;   /* physical 0 would read as the NULL "out of memory" result */
        for (uint64_t page = first; page < end; page++) frames[page].flags = 0;
        range_free_outside(first, end, holes, 3);
    }
    for (uint64_t page = reserved_range.first; page < reserved_range.end && page < frame_count; page++)
        frames[page].flags = FRAME_RESERVED;
    if (real_mode_page) frames[real_mode_page].flags = FRAME_RESERVED;
    for (uint64_t page = metadata_first; page < metadata_first + metadata_pages; page++) {
        frames[page].reference_count = 1;
        frames[page].tag = MEMORY_TAG_MEMORY;
    }
    tag_pages[MEMORY_TAG_MEMORY] += metadata_pages;
    usable_pages = free_pages + metadata_pages;

    serial_puts("[PMM] buddy allocator: usable pages ");
    serial_put_decimal(usable_pages);
    serial_puts(", free ");
    serial_put_decimal(free_pages);
    serial_puts("\n");
}

void *pmm_allocate_page(memory_tag_t tag) {
    uint64_t flags = spinlock_acquire_save(&pmm_lock);
    int64_t page = block_allocate(0, ZONE_NORMAL);
    if (page >= 0) pages_take((uint64_t)page, 1, tag);
    spinlock_release_restore(&pmm_lock, flags);
    return page >= 0 ? (void *)(uintptr_t)((uint64_t)page * PAGE_SIZE) : NULL;
}

/* Every page of the run gets its own reference, so callers may free the pages one by one. */
static void *contiguous_allocate(uint64_t page_count, zone_t highest_zone, memory_tag_t tag) {
    if (page_count == 0 || page_count > frame_count) return NULL;
    int order = order_for(page_count);
    if (order >= ORDER_COUNT) return NULL;
    uint64_t flags = spinlock_acquire_save(&pmm_lock);
    int64_t first = block_allocate(order, highest_zone);
    if (first >= 0) {
        for (uint64_t page = (uint64_t)first + page_count; page < (uint64_t)first + (1ULL << order); page++) block_free(page, 0);
        pages_take((uint64_t)first, page_count, tag);
    }
    spinlock_release_restore(&pmm_lock, flags);
    return first >= 0 ? (void *)(uintptr_t)((uint64_t)first * PAGE_SIZE) : NULL;
}

void *pmm_allocate_contiguous(uint64_t page_count, memory_tag_t tag) {
    return contiguous_allocate(page_count, ZONE_NORMAL, tag);
}

void *pmm_allocate_below(uint64_t page_count, uint64_t highest_address, memory_tag_t tag) {
    if (highest_address >= frame_count * PAGE_SIZE - 1) return contiguous_allocate(page_count, ZONE_NORMAL, tag);
    if (highest_address >= DMA32_PAGE_LIMIT * PAGE_SIZE - 1) return contiguous_allocate(page_count, ZONE_DMA32, tag);
    return NULL;
}

void *pmm_allocate_block_below(uint64_t page_count, uint64_t highest_address, memory_tag_t tag) {
    void *base = pmm_allocate_below(page_count, highest_address, tag);
    if (!base) return NULL;
    uint64_t first = (uint64_t)(uintptr_t)base / PAGE_SIZE;
    uint64_t flags = spinlock_acquire_save(&pmm_lock);
    frames[first].flags = FRAME_BLOCK_HEAD;
    for (uint64_t page = first + 1; page < first + page_count; page++) frames[page].flags = FRAME_BLOCK_TAIL;
    spinlock_release_restore(&pmm_lock, flags);
    return base;
}

void *pmm_allocate_block(uint64_t page_count, memory_tag_t tag) {
    return pmm_allocate_block_below(page_count, UINT64_MAX, tag);
}

static int block_head(uint64_t page) {
    return page < frame_count && frames[page].reference_count && (frames[page].flags & FRAME_BLOCK_HEAD);
}

static uint64_t block_length(uint64_t first) {
    uint64_t page = first + 1;
    while (page < frame_count && (frames[page].flags & FRAME_BLOCK_TAIL)) page++;
    return page - first;
}

uint64_t pmm_block_pages(uint64_t physical) {
    uint64_t first = physical / PAGE_SIZE;
    uint64_t flags = spinlock_acquire_save(&pmm_lock);
    uint64_t page_count = block_head(first) ? block_length(first) : 0;
    spinlock_release_restore(&pmm_lock, flags);
    return page_count;
}

uint64_t pmm_free_block(uint64_t physical) {
    uint64_t first = physical / PAGE_SIZE;
    uint64_t flags = spinlock_acquire_save(&pmm_lock);
    uint64_t page_count = block_head(first) ? block_length(first) : 0;
    for (uint64_t page = first; page < first + page_count; page++) frames[page].flags = 0;
    spinlock_release_restore(&pmm_lock, flags);
    pmm_free_contiguous((void *)(uintptr_t)physical, page_count);
    return page_count;
}

void pmm_split_block(uint64_t physical) {
    uint64_t first = physical / PAGE_SIZE;
    uint64_t flags = spinlock_acquire_save(&pmm_lock);
    uint64_t page_count = block_head(first) ? block_length(first) : 0;
    for (uint64_t page = first; page < first + page_count; page++) frames[page].flags = FRAME_BLOCK_HEAD;
    spinlock_release_restore(&pmm_lock, flags);
}

static page_frame_t *allocated_frame(uint64_t physical) {
    uint64_t page = physical / PAGE_SIZE;
    return page < frame_count && frames[page].reference_count ? &frames[page] : NULL;
}

int pmm_page_reference(uint64_t physical) {
    uint64_t flags = spinlock_acquire_save(&pmm_lock);
    page_frame_t *frame = allocated_frame(physical);
    if (frame) frame->reference_count++;
    spinlock_release_restore(&pmm_lock, flags);
    return frame != NULL;
}

int pmm_page_pin(uint64_t physical) {
    uint64_t flags = spinlock_acquire_save(&pmm_lock);
    page_frame_t *frame = allocated_frame(physical);
    int pinned = frame && frame->pin_count < UINT8_MAX;
    if (pinned) { frame->pin_count++; frame->reference_count++; }
    spinlock_release_restore(&pmm_lock, flags);
    return pinned;
}

void pmm_page_unpin(uint64_t physical) {
    uint64_t flags = spinlock_acquire_save(&pmm_lock);
    page_frame_t *frame = allocated_frame(physical);
    if (frame && frame->pin_count) frame->pin_count--;
    spinlock_release_restore(&pmm_lock, flags);
    pmm_free((void *)(uintptr_t)physical);
}

int pmm_page_pinned(uint64_t physical) {
    uint64_t page = physical / PAGE_SIZE;
    return page < frame_count && __atomic_load_n(&frames[page].pin_count, __ATOMIC_RELAXED) != 0;
}

uint32_t pmm_page_references(uint64_t physical) {
    uint64_t page = physical / PAGE_SIZE;
    return page < frame_count ? __atomic_load_n(&frames[page].reference_count, __ATOMIC_RELAXED) : 0;
}

void pmm_page_owner_set(uint64_t physical, uint32_t owner) {
    uint64_t page = physical / PAGE_SIZE;
    if (page < frame_count) frames[page].owner = owner;
}

uint32_t pmm_page_owner(uint64_t physical) {
    uint64_t page = physical / PAGE_SIZE;
    return page < frame_count && frames[page].reference_count ? frames[page].owner : PAGE_OWNER_NONE;
}

memory_tag_t pmm_page_tag(uint64_t physical) {
    uint64_t page = physical / PAGE_SIZE;
    return page < frame_count && frames[page].reference_count ? (memory_tag_t)frames[page].tag : MEMORY_TAG_COUNT;
}

void pmm_free(void *page_address) {
    uint64_t page = (uint64_t)(uintptr_t)page_address / PAGE_SIZE;
    if (page >= frame_count || (frames[page].flags & FRAME_RESERVED)) return;
    uint64_t flags = spinlock_acquire_save(&pmm_lock);
    page_frame_t *frame = &frames[page];
    if (!frame->reference_count) {
        spinlock_release_restore(&pmm_lock, flags);
        serial_puts("[PMM] error: free of a free page at 0x");
        serial_put_hex(page * PAGE_SIZE, 16);
        serial_puts("\n");
        return;
    }
    uint32_t owner = PAGE_OWNER_NONE;
    memory_tag_t tag = (memory_tag_t)frame->tag;
    if (--frame->reference_count == 0) {
        owner = frame->owner;
        frame->owner = PAGE_OWNER_NONE;
        frame->flags = 0;
        tag_pages[frame->tag]--;
        free_pages++;
        block_free(page, 0);
    }
    spinlock_release_restore(&pmm_lock, flags);
    if (owner != PAGE_OWNER_NONE) page_owner_uncharge(owner, tag);
}

void pmm_free_contiguous(void *base, uint64_t page_count) {
    for (uint64_t page = 0; page < page_count; page++) pmm_free((uint8_t *)base + page * PAGE_SIZE);
}

size_t pmm_free_pages(void)  { return (size_t)free_pages; }
size_t pmm_total_pages(void) { return (size_t)usable_pages; }
uint64_t pmm_tag_pages(memory_tag_t tag) { return tag_pages[tag]; }
