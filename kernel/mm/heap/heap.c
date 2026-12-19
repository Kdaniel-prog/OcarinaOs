/* kernel/mm/heap/heap.c — kernel heap: slab caches for small objects, PMM blocks for large ones, tagged per subsystem (see docs/kernel/memory.md). */
#include "heap.h"
#include "core/panic/panic.h"
#include "mm/physical/pmm.h"
#include "mm/virtual/vmm.h"
#include "hal/platform/serial.h"
#include "hal/cpu/smp/per_cpu.h"

#define PAGE_SIZE            4096u
#define SLAB_MAGIC           0x51AB51ABu
#define OBJECT_FREE          0xFF       /* tag byte of a free slot */
#define RED_ZONE_PATTERN     0xFD
#define POISON_PATTERN       0x6B
#define CPU_CACHE_CAPACITY   8          /* free slots per CPU and size class (Linux SLUB per-CPU freelist, bounded) */
#define CPU_CACHE_BATCH      4          /* slots moved between a CPU cache and its slabs under one cache-lock hold */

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

/* A CPU's free slots of one size class: taken and given back with interrupts off, no lock. Its slots stay tagged free. */
typedef struct cpu_object_cache {
    uint32_t count;
    uint8_t *slots[CPU_CACHE_CAPACITY];
} cpu_object_cache_t;

/* One page per CPU, made at its first allocation; its tag counts may go negative, only their sum is meaningful. */
typedef struct heap_cpu {
    cpu_object_cache_t classes[SIZE_CLASS_COUNT];
    int64_t            tag_bytes[MEMORY_TAG_COUNT];
} heap_cpu_t;

_Static_assert(sizeof(heap_cpu_t) <= 4096, "a CPU's heap caches fit one page");

static uint64_t    heap_pages;
static uint64_t    tag_bytes[MEMORY_TAG_COUNT];   /* slots of the named slab caches and of boot allocations */
static int         cpu_caches_enabled;            /* GS points at the per-CPU block from heap_init on */
static heap_cpu_t *heap_cpus[SMP_MAXIMUM_CPUS];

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
    cpu_caches_enabled = 1;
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

static slab_t *slab_of(const uint8_t *slot) { return (slab_t *)((uintptr_t)slot & ~(uintptr_t)(PAGE_SIZE - 1)); }

static uint8_t *slot_tag(const uint8_t *slot) {
    slab_t *slab = slab_of(slot);
    return &slab->tags[(uint64_t)(slot - slab_slot(slab, 0)) / slab->cache->slot_size];
}

/* Cache locked: one free slot off a partial slab, still tagged free; NULL when the PMM is out of pages. */
static uint8_t *slot_take_locked(slab_cache_t *cache) {
    if (!cache->objects_per_slab) slab_layout(cache);
    slab_t *slab = cache->partial;
    if (!slab) {
        slab = cache->empty ? cache->empty : slab_create(cache);
        cache->empty = NULL;
        if (!slab) return NULL;
        partial_push(cache, slab);
    }
    uint8_t *slot = slab->free_list;
    slab->free_list = *(void **)slot;
    if (--slab->free_count == 0) partial_remove(cache, slab);
    return slot;
}

/* Cache locked: the slot goes back on its slab's free list; returns a second empty slab for the caller to destroy unlocked. */
static slab_t *slot_return_locked(slab_cache_t *cache, uint8_t *slot) {
    slab_t *slab = slab_of(slot);
    *(void **)slot = slab->free_list;
    slab->free_list = slot;
    if (++slab->free_count == 1) partial_push(cache, slab);
    if (slab->free_count != cache->objects_per_slab) return NULL;
    partial_remove(cache, slab);
    if (cache->empty) return slab;
    cache->empty = slab;
    return NULL;
}

static void *out_of_memory(void) {
    serial_puts("[Heap] out of memory\n");
    return NULL;
}

static void *cache_allocate(slab_cache_t *cache, memory_tag_t tag, uint32_t requested) {
    uint64_t flags = spinlock_acquire_save(&cache->lock);
    uint8_t *slot = slot_take_locked(cache);
    if (slot) *slot_tag(slot) = (uint8_t)tag;
    spinlock_release_restore(&cache->lock, flags);
    if (!slot) return out_of_memory();
    counter_add(&tag_bytes[tag], cache->slot_size);
    return slot_hand_out(slot, cache->slot_size, requested);
}

/* Interrupts off: this CPU's caches, made on its first allocation; NULL before heap_init or when no page is free. */
static heap_cpu_t *heap_cpu_current(void) {
    if (!cpu_caches_enabled) return NULL;
    uint32_t index = per_cpu_current()->index;
    if (heap_cpus[index]) return heap_cpus[index];
    void *physical = pmm_allocate_page(MEMORY_TAG_MEMORY);
    if (!physical) return NULL;
    heap_cpu_t *cpu = phys_to_virt((uint64_t)(uintptr_t)physical);
    *cpu = (heap_cpu_t){ 0 };
    __atomic_store_n(&heap_cpus[index], cpu, __ATOMIC_RELEASE);
    return cpu;
}

/* Only this CPU writes its counts; heap_tag_bytes reads them from any CPU. */
static void cpu_tag_add(heap_cpu_t *cpu, memory_tag_t tag, int64_t bytes) {
    __atomic_store_n(&cpu->tag_bytes[tag], cpu->tag_bytes[tag] + bytes, __ATOMIC_RELAXED);
}

static void cpu_cache_refill(slab_cache_t *cache, cpu_object_cache_t *objects) {
    spinlock_acquire(&cache->lock);
    for (uint8_t *slot; objects->count < CPU_CACHE_BATCH && (slot = slot_take_locked(cache)); )
        objects->slots[objects->count++] = slot;
    spinlock_release(&cache->lock);
}

/* The oldest half goes back to the slabs, so the slots most recently freed (still in the CPU's cache lines) stay. */
static void cpu_cache_drain(slab_cache_t *cache, cpu_object_cache_t *objects) {
    slab_t *released[CPU_CACHE_BATCH];
    uint32_t released_count = 0;
    spinlock_acquire(&cache->lock);
    for (uint32_t index = 0; index < CPU_CACHE_BATCH; index++) {
        slab_t *slab = slot_return_locked(cache, objects->slots[index]);
        if (slab) released[released_count++] = slab;
    }
    spinlock_release(&cache->lock);
    objects->count -= CPU_CACHE_BATCH;
    for (uint32_t index = 0; index < objects->count; index++) objects->slots[index] = objects->slots[index + CPU_CACHE_BATCH];
    for (uint32_t index = 0; index < released_count; index++) slab_destroy(released[index]);
}

/* Size classes go through the CPU's cache: an alloc/free pair on one CPU takes no lock and touches no shared line. */
static void *class_allocate(uint64_t class_index, memory_tag_t tag, uint32_t requested) {
    slab_cache_t *cache = &size_classes[class_index];
    uint64_t flags = interrupts_save_and_disable();
    heap_cpu_t *cpu = heap_cpu_current();
    if (!cpu) {
        interrupts_restore(flags);
        return cache_allocate(cache, tag, requested);
    }
    cpu_object_cache_t *objects = &cpu->classes[class_index];
    if (!objects->count) cpu_cache_refill(cache, objects);
    uint8_t *slot = objects->count ? objects->slots[--objects->count] : NULL;
    if (slot) {
        __atomic_store_n(slot_tag(slot), (uint8_t)tag, __ATOMIC_RELAXED);
        cpu_tag_add(cpu, tag, cache->slot_size);
    }
    interrupts_restore(flags);
    return slot ? slot_hand_out(slot, cache->slot_size, requested) : out_of_memory();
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
        if (needed <= size_classes[index].slot_size) return class_allocate(index, tag, (uint32_t)size);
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

/* A freed size-class slot goes into the CPU's cache; 0 before heap_init, when the caller frees it under the cache lock. */
static int class_free(slab_cache_t *cache, uint8_t *slot, uint8_t tag) {
    uint64_t flags = interrupts_save_and_disable();
    heap_cpu_t *cpu = heap_cpu_current();
    if (!cpu) {
        interrupts_restore(flags);
        return 0;
    }
    cpu_object_cache_t *objects = &cpu->classes[cache - size_classes];
    if (objects->count == CPU_CACHE_CAPACITY) cpu_cache_drain(cache, objects);
    objects->slots[objects->count++] = slot;
    cpu_tag_add(cpu, tag, -(int64_t)cache->slot_size);
    interrupts_restore(flags);
    return 1;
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
    uint8_t tag = __atomic_exchange_n(&slab->tags[index], (uint8_t)OBJECT_FREE, __ATOMIC_ACQ_REL);   /* exact even across CPUs */
    if (tag == OBJECT_FREE) {
        heap_report_corruption("double free", pointer);
        return;
    }
    slot_take_back(slot, cache->slot_size, pointer);
    if (cache >= size_classes && cache < size_classes + SIZE_CLASS_COUNT && class_free(cache, slot, tag)) return;
    uint64_t flags = spinlock_acquire_save(&cache->lock);
    slab_t *released = slot_return_locked(cache, slot);
    spinlock_release_restore(&cache->lock, flags);
    counter_add(&tag_bytes[tag], -(int64_t)cache->slot_size);
    if (released) slab_destroy(released);
}

void kfree(void *pointer) {
    if (!pointer) return;
    uint8_t *slot = (uint8_t *)pointer - HEAP_RED_ZONE_BYTES;
    slab_t *slab = slab_of(slot);
    if ((uint8_t *)slab == slot) large_free(slot, pointer);
    else if (slab->magic == SLAB_MAGIC) slab_free(slab, pointer);
    else heap_report_corruption("free of a non-heap pointer", pointer);
}

/* The named caches' count plus every CPU's; the CPU counts are read without stopping them, so a live total may be a slot off. */
uint64_t heap_tag_bytes(memory_tag_t tag) {
    int64_t total = (int64_t)__atomic_load_n(&tag_bytes[tag], __ATOMIC_RELAXED);
    for (uint32_t index = 0; index < SMP_MAXIMUM_CPUS; index++) {
        heap_cpu_t *cpu = __atomic_load_n(&heap_cpus[index], __ATOMIC_ACQUIRE);
        if (cpu) total += __atomic_load_n(&cpu->tag_bytes[tag], __ATOMIC_RELAXED);
    }
    return total > 0 ? (uint64_t)total : 0;
}
uint64_t heap_capacity_bytes(void) { return heap_pages * PAGE_SIZE; }
