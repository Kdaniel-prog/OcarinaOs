#include "heap.h"
#include "../../hal/serial.h"

/* ── Simple first-fit free-list heap ──────────────────────────────────────
 * 2 MB static array in BSS; no page mapping needed.
 * Each block: [block_t header][user data…]
 * ───────────────────────────────────────────────────────────────────────── */

#define HEAP_SIZE   (2 * 1024 * 1024)   /* 2 MB */
#define BLK_MAGIC   0xA110CA7Eu

typedef struct block {
    uint32_t      magic;
    uint32_t      size;     /* usable bytes after header */
    uint32_t      free;
    uint32_t      _pad;
    struct block *next;
} block_t;

static uint8_t  heap_mem[HEAP_SIZE];
static block_t *heap_head  = (block_t*)0;
static uint64_t heap_used  = 0;

void heap_init(void) {
    heap_head        = (block_t *)heap_mem;
    heap_head->magic = BLK_MAGIC;
    heap_head->size  = HEAP_SIZE - sizeof(block_t);
    heap_head->free  = 1;
    heap_head->next  = (block_t*)0;
    serial_puts("[Heap] Kernel heap initialized (2 MB).\n");
}

void *kmalloc(size_t size) {
    if (!size) return (void*)0;
    /* 8-byte align */
    size = (size + 7u) & ~7u;

    block_t *b = heap_head;
    while (b) {
        if (b->free && b->size >= (uint32_t)size) {
            /* Split if there is room for another header + min 8 bytes */
            if (b->size >= (uint32_t)size + sizeof(block_t) + 8u) {
                block_t *nb = (block_t *)((uint8_t *)b + sizeof(block_t) + size);
                nb->magic = BLK_MAGIC;
                nb->size  = b->size - (uint32_t)size - (uint32_t)sizeof(block_t);
                nb->free  = 1;
                nb->next  = b->next;
                b->next   = nb;
                b->size   = (uint32_t)size;
            }
            b->free = 0;
            heap_used += b->size;
            return (void *)((uint8_t *)b + sizeof(block_t));
        }
        b = b->next;
    }
    serial_puts("[Heap] kmalloc: out of memory!\n");
    return (void*)0;
}

void kfree(void *ptr) {
    if (!ptr) return;
    block_t *b = (block_t *)((uint8_t *)ptr - sizeof(block_t));
    if (b->magic != BLK_MAGIC) return;
    if (b->free) return;
    heap_used -= b->size;
    b->free = 1;
    /* Coalesce with following free blocks */
    while (b->next && b->next->free) {
        b->size += (uint32_t)sizeof(block_t) + b->next->size;
        b->next  = b->next->next;
    }
}

void heap_stats(uint64_t *used, uint64_t *free_bytes, uint64_t *total) {
    *total      = HEAP_SIZE - sizeof(block_t);
    *used       = heap_used;
    *free_bytes = *total - heap_used;
}
