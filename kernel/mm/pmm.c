/* kernel/mm/pmm.c — bitmap physical page allocator with reference counts and accounting tags (see docs/memory.md). */
#include "pmm.h"
#include "platform/serial.h"
#include "cpu/spinlock.h"

#define PAGE_SIZE 4096ULL
#define BITS_PER_BYTE 8

typedef struct {
    uint32_t reference_count;   /* 0 = free */
    uint8_t  tag;               /* memory_tag_t charged while allocated */
} page_frame_t;

static spinlock_t    pmm_lock = SPINLOCK_INITIALIZER;
static uint8_t      *bitmap;        /* 1 bit per page, 1 = used or not RAM; HHDM address */
static page_frame_t *frames;
static uint64_t      frame_count;   /* pages covered by the bitmap */
static uint64_t      usable_pages;
static uint64_t      free_pages;
static uint64_t      tag_pages[MEMORY_TAG_COUNT];

static void bitmap_set(uint64_t page_index)   { bitmap[page_index / BITS_PER_BYTE] |= (uint8_t)(1 << (page_index % BITS_PER_BYTE)); }
static void bitmap_clear(uint64_t page_index) { bitmap[page_index / BITS_PER_BYTE] &= (uint8_t)~(1 << (page_index % BITS_PER_BYTE)); }
static int  bitmap_test(uint64_t page_index)  { return (bitmap[page_index / BITS_PER_BYTE] >> (page_index % BITS_PER_BYTE)) & 1; }

static void page_take(uint64_t page_index, memory_tag_t tag) {
    bitmap_set(page_index);
    frames[page_index].reference_count = 1;
    frames[page_index].tag = (uint8_t)tag;
    tag_pages[tag]++;
    free_pages--;
}

static void page_give_back(uint64_t page_index) {
    bitmap_clear(page_index);
    tag_pages[frames[page_index].tag]--;
    free_pages++;
}

void pmm_init(struct limine_memmap_response *memmap, uint64_t hhdm_offset) {
    uint64_t highest = 0;
    for (uint64_t index = 0; index < memmap->entry_count; index++) {
        struct limine_memmap_entry *entry = memmap->entries[index];
        if (entry->type == LIMINE_MEMMAP_USABLE && entry->base + entry->length > highest)
            highest = entry->base + entry->length;
    }
    frame_count = highest / PAGE_SIZE;
    uint64_t bitmap_bytes = (frame_count + BITS_PER_BYTE - 1) / BITS_PER_BYTE;
    uint64_t frames_offset = (bitmap_bytes + sizeof(page_frame_t) - 1) & ~(sizeof(page_frame_t) - 1);
    uint64_t metadata_bytes = frames_offset + frame_count * sizeof(page_frame_t);
    uint64_t metadata_physical = 0;
    for (uint64_t index = 0; index < memmap->entry_count; index++) {
        struct limine_memmap_entry *entry = memmap->entries[index];
        if (entry->type == LIMINE_MEMMAP_USABLE && entry->length >= metadata_bytes) {
            metadata_physical = entry->base;
            break;
        }
    }
    if (!metadata_physical) {
        serial_puts("[PMM] PANIC: no usable region for the page bitmap\n");
        for (;;) __asm__ volatile ("hlt");
    }
    bitmap = (uint8_t *)(hhdm_offset + metadata_physical);
    frames = (page_frame_t *)(bitmap + frames_offset);
    for (uint64_t index = 0; index < bitmap_bytes; index++) bitmap[index] = 0xFF;
    for (uint64_t index = 0; index < frame_count; index++) frames[index] = (page_frame_t){ 0, 0 };

    for (uint64_t index = 0; index < memmap->entry_count; index++) {
        struct limine_memmap_entry *entry = memmap->entries[index];
        if (entry->type != LIMINE_MEMMAP_USABLE) continue;
        for (uint64_t page = entry->base / PAGE_SIZE; page < (entry->base + entry->length) / PAGE_SIZE; page++) {
            bitmap_clear(page);
            free_pages++;
        }
    }
    uint64_t metadata_first = metadata_physical / PAGE_SIZE;
    uint64_t metadata_pages = (metadata_bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    for (uint64_t page = metadata_first; page < metadata_first + metadata_pages; page++) page_take(page, MEMORY_TAG_MEMORY);
    usable_pages = free_pages + metadata_pages;

    serial_puts("[PMM] usable pages: ");
    serial_put_decimal(usable_pages);
    serial_puts(", free: ");
    serial_put_decimal(free_pages);
    serial_puts("\n");
}

void *pmm_allocate_page(memory_tag_t tag) {
    uint64_t flags = spinlock_acquire_save(&pmm_lock);
    for (uint64_t page = 0; page < frame_count; page++) {
        if (bitmap_test(page)) continue;
        page_take(page, tag);
        spinlock_release_restore(&pmm_lock, flags);
        return (void *)(uintptr_t)(page * PAGE_SIZE);
    }
    spinlock_release_restore(&pmm_lock, flags);
    return NULL;
}

static page_frame_t *allocated_frame(uint64_t physical) {
    uint64_t page_index = physical / PAGE_SIZE;
    return page_index < frame_count && frames[page_index].reference_count ? &frames[page_index] : NULL;
}

int pmm_page_reference(uint64_t physical) {
    uint64_t flags = spinlock_acquire_save(&pmm_lock);
    page_frame_t *frame = allocated_frame(physical);
    if (frame) frame->reference_count++;
    spinlock_release_restore(&pmm_lock, flags);
    return frame != NULL;
}

void pmm_free(void *page) {
    uint64_t physical = (uint64_t)(uintptr_t)page;
    uint64_t flags = spinlock_acquire_save(&pmm_lock);
    page_frame_t *frame = allocated_frame(physical);
    if (frame && --frame->reference_count == 0) page_give_back(physical / PAGE_SIZE);
    spinlock_release_restore(&pmm_lock, flags);
}

size_t pmm_free_pages(void)  { return (size_t)free_pages; }
size_t pmm_total_pages(void) { return (size_t)usable_pages; }
uint64_t pmm_tag_pages(memory_tag_t tag) { return tag_pages[tag]; }

void *pmm_allocate_contiguous(uint64_t page_count, memory_tag_t tag) {
    if (page_count == 0 || page_count > frame_count) return NULL;
    uint64_t flags = spinlock_acquire_save(&pmm_lock);
    for (uint64_t first = 0; first + page_count <= frame_count; first++) {
        if (bitmap_test(first)) continue;
        uint64_t run = 1;
        while (run < page_count && !bitmap_test(first + run)) run++;
        if (run < page_count) { first += run; continue; }
        for (uint64_t page = first; page < first + page_count; page++) page_take(page, tag);
        spinlock_release_restore(&pmm_lock, flags);
        return (void *)(uintptr_t)(first * PAGE_SIZE);
    }
    spinlock_release_restore(&pmm_lock, flags);
    return NULL;
}

void pmm_free_contiguous(void *base, uint64_t page_count) {
    for (uint64_t page = 0; page < page_count; page++) pmm_free((uint8_t *)base + page * PAGE_SIZE);
}
