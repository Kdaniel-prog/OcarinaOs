/* kernel/mm/heap/heap.c — kernel heap: slab caches for small objects, PMM blocks for large ones, tagged per subsystem (see docs/kernel/memory.md). */
#include "heap.h"
#include "core/panic/panic.h"
#include "mm/physical/pmm.h"
#include "mm/virtual/vmm.h"
#include "hal/platform/serial.h"
#include "core/panic/panic.h"

#define PAGE_SIZE            4096u
#define SLAB_MAGIC           0x51AB51ABu
#define OBJECT_FREE          0xFF       /* tag byte of a free slot */
#define RED_ZONE_PATTERN     0xFD
#define POISON_PATTERN       0x6B

/* Lives at the start of its page (slots start after it, never page-aligned), so kfree finds it by rounding down. */
typedef struct slab {
    uint32_t      magic;
    uint16_t      free_count;
    uint16_t      reserved;
    slab_cache_t *cache;
    struct slab  *next;         /* cache->partial list */
    struct slab  *previous;
    void         *free_list;    /* free slots, linked through their first 8 bytes */
    uint8_t       tags[];       /* per slot: memory_tag_t, or OBJECT_FREE */
} slab_t;

/* Slot sizes chosen so 1, 2 or 4 slots fill a page exactly; above the last class kmalloc takes whole pages. */
static slab_cache_t size_classes[] = {
    { .slot_size = 16 },  { .slot_size = 32 },  { .slot_size = 64 },   { .slot_size = 128 },
    { .slot_size = 256 }, { .slot_size = 512 }, { .slot_size = 1008 }, { .slot_size = 2016 },
};
#define SIZE_CLASS_COUNT (sizeof(size_classes) / sizeof(size_classes[0]))

static uint64_t heap_pages;
static uint64_t tag_bytes[MEMORY_TAG_COUNT];

static void heap_report_corruption(const char *problem, const void *pointer) {
    if (HEAP_DEBUG) kernel_panic("heap: %s at %p", problem, pointer);
    serial_puts("[HEAP] error: ");
    serial_puts(problem);
    serial_puts(" at 0x");
    serial_put_hex((uint64_t)(uintptr_t)pointer, 16);
    serial_puts("\n");
}

static void fill(uint8_t *bytes, uint8_t value, uint64_t length) {
    for (uint64_t index = 0; index < length; index++) bytes[index] = value;
}

static int bytes_all_equal(const uint8_t *bytes, uint64_t length, uint8_t value) {
    for (uint64_t index = 0; index < length; index++) if (bytes[index] != value) return 0;
    return 1;
}

static void counter_add(uint64_t *counter, int64_t amount) { __atomic_add_fetch(counter, (uint64_t)amount, __ATOMIC_RELAXED); }

/* Debug layout of a slot: [requested (4 bytes) + red zone][caller's bytes][red zone up to the slot end]. */
static void *slot_hand_out(uint8_t *slot, uint64_t slot_bytes, uint32_t requested) {
    if (HEAP_DEBUG) {
        fill(slot, RED_ZONE_PATTERN, slot_bytes);
        *(uint32_t *)slot = requested;
    }
    return slot + HEAP_RED_ZONE_BYTES;
}

static void slot_take_back(uint8_t *slot, uint64_t slot_bytes, const void *pointer) {
    if (!HEAP_DEBUG) return;
    uint32_t requested = *(uint32_t *)slot;
    uint64_t tail = HEAP_RED_ZONE_BYTES + (uint64_t)requested;
    if (tail > slot_bytes || !bytes_all_equal(slot + sizeof(uint32_t), HEAP_RED_ZONE_BYTES - sizeof(uint32_t), RED_ZONE_PATTERN) ||
        !bytes_all_equal(slot + tail, slot_bytes - tail, RED_ZONE_PATTERN))
        heap_report_corruption("red zone overwritten", pointer);
    fill(slot, POISON_PATTERN, slot_bytes);
}

void heap_init(void) {
    serial_puts(HEAP_DEBUG ? "[Heap] slab heap ready, grows on demand (debug red zones + poison).\n"
                           : "[Heap] slab heap ready, grows on demand.\n");
}

static uint64_t align_up(uint64_t value, uint64_t alignment) { return (value + alignment - 1) & ~(alignment - 1); }

static void slab_layout(slab_cache_t *cache) {
    uint32_t count = (uint32_t)((PAGE_SIZE - sizeof(slab_t)) / (cache->slot_size + 1));
    while (align_up(sizeof(slab_t) + count, HEAP_ALIGNMENT) + (uint64_t)count * cache->slot_size > PAGE_SIZE) count--;
    cache->objects_per_slab = (uint16_t)count;
    cache->objects_offset = (uint16_t)align_up(sizeof(slab_t) + count, HEAP_ALIGNMENT);
}

static uint8_t *slab_slot(slab_t *slab, uint32_t index) {
    return (uint8_t *)slab + slab->cache->objects_offset + (uint64_t)index * slab->cache->slot_size;
}

static slab_t *slab_create(slab_cache_t *cache) {
    void *physical = pmm_allocate_page(MEMORY_TAG_MEMORY);
    if (!physical) return NULL;
    slab_t *slab = phys_to_virt((uint64_t)(uintptr_t)physical);
    slab->magic = SLAB_MAGIC;
    slab->cache = cache;
    slab->free_count = cache->objects_per_slab;
    slab->free_list = NULL;
    for (uint32_t index = cache->objects_per_slab; index-- > 0;) {
        uint8_t *slot = slab_slot(slab, index);
        *(void **)slot = slab->free_list;
        slab->free_list = slot;
        slab->tags[index] = OBJECT_FREE;
    }
    counter_add(&heap_pages, 1);
    return slab;
}

static void slab_destroy(slab_t *slab) {
    slab->magic = 0;
    pmm_free((void *)(uintptr_t)virt_to_phys(slab));
    counter_add(&heap_pages, -1);
}

static void partial_push(slab_cache_t *cache, slab_t *slab) {
    slab->previous = NULL;
    slab->next = cache->partial;
    if (slab->next) slab->next->previous = slab;
    cache->partial = slab;
}

static void partial_remove(slab_cache_t *cache, slab_t *slab) {
    if (slab->previous) slab->previous->next = slab->next;
    else cache->partial = slab->next;
    if (slab->next) slab->next->previous = slab->previous;
}

static void *cache_allocate(slab_cache_t *cache, memory_tag_t tag, uint32_t requested) {
    uint64_t flags = spinlock_acquire_save(&cache->lock);
    if (!cache->objects_per_slab) slab_layout(cache);
    slab_t *slab = cache->partial;
    if (!slab) {
        slab = cache->empty ? cache->empty : slab_create(cache);
        cache->empty = NULL;
        if (!slab) {
            spinlock_release_restore(&cache->lock, flags);
            serial_puts("[Heap] out of memory\n");
            return NULL;
        }
        partial_push(cache, slab);
    }
    uint8_t *slot = slab->free_list;
    slab->free_list = *(void **)slot;
    if (--slab->free_count == 0) partial_remove(cache, slab);
    slab->tags[(slot - slab_slot(slab, 0)) / cache->slot_size] = (uint8_t)tag;
    spinlock_release_restore(&cache->lock, flags);
    counter_add(&tag_bytes[tag], cache->slot_size);
    return slot_hand_out(slot, cache->slot_size, requested);
}

void *slab_cache_allocate(slab_cache_t *cache, memory_tag_t tag) {
    return cache_allocate(cache, tag, cache->slot_size - 2 * HEAP_RED_ZONE_BYTES);
}

/* Large allocations are whole PMM blocks charged to the caller's tag; their page-aligned start tells kfree apart from slab slots. */
static void *large_allocate(uint64_t needed, memory_tag_t tag, uint32_t requested) {
    uint64_t page_count = (needed + PAGE_SIZE - 1) / PAGE_SIZE;
    void *physical = pmm_allocate_block(page_count, tag);
    if (!physical) {
        serial_puts("[Heap] out of memory\n");
        return NULL;
    }
    return slot_hand_out(phys_to_virt((uint64_t)(uintptr_t)physical), page_count * PAGE_SIZE, requested);
}

void *heap_allocate(size_t size, memory_tag_t tag) {
    if (!size || size > UINT32_MAX) return NULL;
    uint64_t needed = size + 2 * HEAP_RED_ZONE_BYTES;
    for (uint64_t index = 0; index < SIZE_CLASS_COUNT; index++)
        if (needed <= size_classes[index].slot_size) return cache_allocate(&size_classes[index], tag, (uint32_t)size);
    return large_allocate(needed, tag, (uint32_t)size);
}

static void large_free(uint8_t *slot, const void *pointer) {
    uint64_t physical = virt_to_phys(slot);
    if (HEAP_DEBUG) {
        uint64_t page_count = pmm_block_pages(physical);
        if (page_count) slot_take_back(slot, page_count * PAGE_SIZE, pointer);
    }
    if (!pmm_free_block(physical)) heap_report_corruption("free of a non-heap pointer or double free", pointer);
}

static void slab_free(slab_t *slab, const void *pointer) {
    slab_cache_t *cache = slab->cache;
    uint8_t *slot = (uint8_t *)pointer - HEAP_RED_ZONE_BYTES;
    uint64_t offset = (uint64_t)(slot - slab_slot(slab, 0));
    uint64_t index = offset / cache->slot_size;
    if (slot < slab_slot(slab, 0) || offset % cache->slot_size || index >= cache->objects_per_slab) {
        heap_report_corruption("free of a non-heap pointer", pointer);
        return;
    }
    uint64_t flags = spinlock_acquire_save(&cache->lock);
    uint8_t tag = slab->tags[index];
    if (tag == OBJECT_FREE) {
        spinlock_release_restore(&cache->lock, flags);
        heap_report_corruption("double free", pointer);
        return;
    }
    slot_take_back(slot, cache->slot_size, pointer);
    slab->tags[index] = OBJECT_FREE;
    *(void **)slot = slab->free_list;
    slab->free_list = slot;
    if (++slab->free_count == 1) partial_push(cache, slab);
    slab_t *released = NULL;
    if (slab->free_count == cache->objects_per_slab) {
        partial_remove(cache, slab);
        if (cache->empty) released = slab;
        else cache->empty = slab;
    }
    spinlock_release_restore(&cache->lock, flags);
    counter_add(&tag_bytes[tag], -(int64_t)cache->slot_size);
    if (released) slab_destroy(released);
}

void kfree(void *pointer) {
    if (!pointer) return;
    uint8_t *slot = (uint8_t *)pointer - HEAP_RED_ZONE_BYTES;
    slab_t *slab = (slab_t *)((uintptr_t)slot & ~(uintptr_t)(PAGE_SIZE - 1));
    if ((uint8_t *)slab == slot) large_free(slot, pointer);
    else if (slab->magic == SLAB_MAGIC) slab_free(slab, pointer);
    else heap_report_corruption("free of a non-heap pointer", pointer);
}

uint64_t heap_tag_bytes(memory_tag_t tag) { return tag_bytes[tag]; }
uint64_t heap_capacity_bytes(void) { return heap_pages * PAGE_SIZE; }
