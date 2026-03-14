#include "pmm.h"
#include "../../hal/serial.h"

#define PAGE_SIZE 4096

// Simple bitmap-based physical memory manager
// Each bit = 1 physical page (4KB)
// 0 = free, 1 = used

static uint8_t  *bitmap      = NULL;  /* HHDM virtual pointer to bitmap */
static uint64_t  bitmap_phys = 0;     /* physical base of bitmap region */
static uint64_t  bitmap_size = 0; // in bytes
static uint64_t  total_pages = 0;
static uint64_t  free_pages  = 0;
static uint64_t  base_addr   = 0; // lowest managed physical address
static uint64_t  g_hhdm_off  = 0; // HHDM offset (set in pmm_init)

static void bitmap_set(uint64_t page_idx) {
    bitmap[page_idx / 8] |= (1 << (page_idx % 8));
}

static void bitmap_clear(uint64_t page_idx) {
    bitmap[page_idx / 8] &= ~(1 << (page_idx % 8));
}

static int bitmap_test(uint64_t page_idx) {
    return (bitmap[page_idx / 8] >> (page_idx % 8)) & 1;
}

// Minimal hex printer (no printf available)
static void serial_hex(uint64_t val) {
    char buf[17];
    buf[16] = '\0';
    for (int i = 15; i >= 0; i--) {
        int nibble = val & 0xF;
        buf[i] = nibble < 10 ? '0' + nibble : 'a' + nibble - 10;
        val >>= 4;
    }
    // Trim leading zeros (keep at least 1 digit)
    char *p = buf;
    while (*p == '0' && *(p+1) != '\0') p++;
    serial_puts("0x");
    serial_puts(p);
}

void pmm_init(struct limine_memmap_response *memmap, uint64_t hhdm_offset) {
    g_hhdm_off = hhdm_offset;
    // Pass 1: find the highest physical address
    uint64_t highest = 0;
    for (uint64_t i = 0; i < memmap->entry_count; i++) {
        struct limine_memmap_entry *e = memmap->entries[i];
        uint64_t end = e->base + e->length;
        if (end > highest) highest = end;
    }

    total_pages = highest / PAGE_SIZE;
    bitmap_size = (total_pages + 7) / 8;

    // Pass 2: place bitmap in first usable region large enough
    for (uint64_t i = 0; i < memmap->entry_count; i++) {
        struct limine_memmap_entry *e = memmap->entries[i];
        if (e->type == LIMINE_MEMMAP_USABLE && e->length >= bitmap_size) {
            bitmap_phys = e->base;
            bitmap      = (uint8_t *)(g_hhdm_off + e->base); /* HHDM virt addr */
            base_addr   = 0;
            break;
        }
    }

    if (bitmap == NULL) {
        serial_puts("[PMM] FATAL: No usable region for bitmap!\n");
        for (;;) __asm__ volatile ("hlt");
    }

    // Mark everything as used
    for (uint64_t i = 0; i < bitmap_size; i++) bitmap[i] = 0xFF;

    // Pass 3: free usable regions
    for (uint64_t i = 0; i < memmap->entry_count; i++) {
        struct limine_memmap_entry *e = memmap->entries[i];
        if (e->type != LIMINE_MEMMAP_USABLE) continue;

        uint64_t start_page = e->base / PAGE_SIZE;
        uint64_t page_count = e->length / PAGE_SIZE;
        for (uint64_t p = start_page; p < start_page + page_count; p++) {
            bitmap_clear(p);
            free_pages++;
        }
    }

    // Mark bitmap pages as used
    uint64_t bm_start = bitmap_phys / PAGE_SIZE;
    uint64_t bm_pages = (bitmap_size + PAGE_SIZE - 1) / PAGE_SIZE;
    for (uint64_t p = bm_start; p < bm_start + bm_pages; p++) {
        if (!bitmap_test(p)) {
            bitmap_set(p);
            free_pages--;
        }
    }

    serial_puts("[PMM] Total pages: ");
    serial_hex(total_pages);
    serial_puts("  Free pages: ");
    serial_hex(free_pages);
    serial_puts("\n");
}

void *pmm_alloc(void) {
    for (uint64_t i = 0; i < total_pages; i++) {
        if (!bitmap_test(i)) {
            bitmap_set(i);
            free_pages--;
            return (void *)(uintptr_t)(i * PAGE_SIZE);
        }
    }
    return NULL; // OOM
}

void pmm_free(void *page) {
    uint64_t idx = (uint64_t)(uintptr_t)page / PAGE_SIZE;
    if (idx < total_pages && bitmap_test(idx)) {
        bitmap_clear(idx);
        free_pages++;
    }
}

size_t pmm_free_pages(void) {
    return (size_t)free_pages;
}

void *pmm_alloc_contiguous(uint64_t n)
{
    if (n == 0 || n > total_pages) return NULL;

    for (uint64_t i = 0; i + n <= total_pages; i++) {
        /* Quick check: page i must be free before scanning the run */
        if (bitmap_test(i)) continue;

        /* Verify all n pages in the run are free */
        uint64_t j;
        for (j = 1; j < n; j++) {
            if (bitmap_test(i + j)) break;
        }
        if (j < n) {
            i += j;   /* skip past the used page */
            continue;
        }

        /* Found a free run of n pages — mark them all used */
        for (uint64_t k = 0; k < n; k++) {
            bitmap_set(i + k);
            free_pages--;
        }
        return (void *)(uintptr_t)((i) * 4096ULL);
    }
    return NULL;   /* no contiguous run available */
}

void pmm_free_contiguous(void *base, uint64_t n)
{
    uint8_t *p = (uint8_t *)base;
    for (uint64_t i = 0; i < n; i++)
        pmm_free(p + i * 4096ULL);
}
