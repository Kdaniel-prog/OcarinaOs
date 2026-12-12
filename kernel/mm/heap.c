/* kernel/mm/heap.c — first-fit free-list heap in a static 8 MB array, tagged per subsystem (see docs/memory.md). */
#include "heap.h"
#include "platform/serial.h"
#include "cpu/spinlock.h"

#define HEAP_SIZE            (8 * 1024 * 1024)
#define HEAP_ALIGNMENT       8u
#define HEAP_MINIMUM_SPLIT   8u
#define BLOCK_MAGIC          0xA110CA7Eu
#define HEAP_RED_ZONE_BYTES  (HEAP_DEBUG ? 16u : 0u)
#define RED_ZONE_PATTERN     0xFD
#define POISON_PATTERN       0x6B

typedef struct block {
    uint32_t      magic;
    uint32_t      size;        /* usable bytes after the header */
    uint32_t      requested;   /* bytes the caller asked for */
    uint8_t       free;
    uint8_t       tag;
    uint16_t      reserved;
    struct block *next;
} block_t;

static uint8_t    heap_memory[HEAP_SIZE];
static block_t   *heap_head;
static spinlock_t heap_lock = SPINLOCK_INITIALIZER;
static uint64_t   tag_bytes[MEMORY_TAG_COUNT];

static void heap_report_corruption(const char *problem, const void *pointer) {
    serial_puts(HEAP_DEBUG ? "[HEAP] PANIC: " : "[HEAP] error: ");
    serial_puts(problem);
    serial_puts(" at 0x");
    serial_put_hex((uint64_t)(uintptr_t)pointer, 16);
    serial_puts("\n");
    if (HEAP_DEBUG) for (;;) __asm__ volatile ("cli; hlt");
}

static uint8_t *block_data(block_t *block) { return (uint8_t *)block + sizeof(block_t); }

static void fill(uint8_t *bytes, uint8_t value, uint64_t length) {
    for (uint64_t index = 0; index < length; index++) bytes[index] = value;
}

static int bytes_all_equal(const uint8_t *bytes, uint64_t length, uint8_t value) {
    for (uint64_t index = 0; index < length; index++) if (bytes[index] != value) return 0;
    return 1;
}

static int red_zones_intact(block_t *block) {
    uint8_t *data = block_data(block);
    uint32_t tail = HEAP_RED_ZONE_BYTES + block->requested;
    return bytes_all_equal(data, HEAP_RED_ZONE_BYTES, RED_ZONE_PATTERN) &&
           bytes_all_equal(data + tail, block->size - tail, RED_ZONE_PATTERN);
}

void heap_init(void) {
    heap_head        = (block_t *)heap_memory;
    heap_head->magic = BLOCK_MAGIC;
    heap_head->size  = HEAP_SIZE - sizeof(block_t);
    heap_head->free  = 1;
    heap_head->next  = NULL;
    serial_puts(HEAP_DEBUG ? "[Heap] Kernel heap initialized (8 MB, debug red zones + poison).\n"
                           : "[Heap] Kernel heap initialized (8 MB).\n");
}

static void block_split(block_t *block, uint32_t size) {
    if (block->size < size + sizeof(block_t) + HEAP_MINIMUM_SPLIT) return;
    block_t *rest = (block_t *)(block_data(block) + size);
    rest->magic = BLOCK_MAGIC;
    rest->size  = block->size - size - (uint32_t)sizeof(block_t);
    rest->free  = 1;
    rest->next  = block->next;
    block->next = rest;
    block->size = size;
}

void *heap_allocate(size_t size, memory_tag_t tag) {
    if (!size) return NULL;
    uint32_t needed = ((uint32_t)size + 2 * HEAP_RED_ZONE_BYTES + HEAP_ALIGNMENT - 1) & ~(HEAP_ALIGNMENT - 1);
    uint64_t flags = spinlock_acquire_save(&heap_lock);
    for (block_t *block = heap_head; block; block = block->next) {
        if (!block->free || block->size < needed) continue;
        block_split(block, needed);
        block->free      = 0;
        block->tag       = (uint8_t)tag;
        block->requested = (uint32_t)size;
        tag_bytes[tag]  += block->size;
        if (HEAP_DEBUG) fill(block_data(block), RED_ZONE_PATTERN, block->size);
        spinlock_release_restore(&heap_lock, flags);
        return block_data(block) + HEAP_RED_ZONE_BYTES;
    }
    spinlock_release_restore(&heap_lock, flags);
    serial_puts("[Heap] kmalloc: out of memory!\n");
    return NULL;
}

void kfree(void *pointer) {
    if (!pointer) return;
    block_t *block = (block_t *)((uint8_t *)pointer - HEAP_RED_ZONE_BYTES - sizeof(block_t));
    uint64_t flags = spinlock_acquire_save(&heap_lock);
    if (block->magic != BLOCK_MAGIC || block->free) {
        spinlock_release_restore(&heap_lock, flags);
        heap_report_corruption(block->magic != BLOCK_MAGIC ? "free of a non-heap pointer" : "double free", pointer);
        return;
    }
    if (HEAP_DEBUG && !red_zones_intact(block)) heap_report_corruption("red zone overwritten", pointer);
    if (HEAP_DEBUG) fill(block_data(block), POISON_PATTERN, block->size);
    tag_bytes[block->tag] -= block->size;
    block->free = 1;
    while (block->next && block->next->free) {
        block->size += (uint32_t)sizeof(block_t) + block->next->size;
        block->next  = block->next->next;
    }
    spinlock_release_restore(&heap_lock, flags);
}

uint64_t heap_tag_bytes(memory_tag_t tag) { return tag_bytes[tag]; }
uint64_t heap_capacity_bytes(void) { return HEAP_SIZE; }
