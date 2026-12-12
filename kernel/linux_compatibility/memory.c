/* kernel/linux_compatibility/memory.c — kmalloc size classes, page allocation, vmalloc and slab caches (see docs/drivers/linux-driver-compatibility.md). */
#include <linux/slab.h>
#include <linux/gfp.h>
#include <linux/mm.h>
#include <linux/vmalloc.h>
#include <linux/list.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include "kernel_bridge.h"

#define SLAB_MAGIC              0x51ab51abu
#define SMALLEST_OBJECT_SHIFT   4
#define LARGEST_OBJECT_SHIFT    11
#define SIZE_CLASS_COUNT        (LARGEST_OBJECT_SHIFT - SMALLEST_OBJECT_SHIFT + 1)

struct slab_free_object {
    struct slab_free_object *next;
};

struct slab_page {
    u32 magic;
    u32 object_size;
    u32 free_count;
    u32 object_count;
    struct slab_free_object *free_list;
    struct list_head partial_entry;
};

struct large_allocation {
    void            *address;
    unsigned long    page_count;
    struct list_head entry;
};

struct kmem_cache {
    const char  *name;
    unsigned int object_size;
    void       (*constructor)(void *object);
};

static struct list_head partial_slabs[SIZE_CLASS_COUNT];
static bool partial_slabs_ready;
static LIST_HEAD(large_allocations);
static DEFINE_SPINLOCK(allocator_lock);

static unsigned int size_class_index(size_t size)
{
    unsigned int shift = SMALLEST_OBJECT_SHIFT;
    while ((1UL << shift) < size)
        shift++;
    return shift - SMALLEST_OBJECT_SHIFT;
}

static struct slab_page *slab_page_create(unsigned int object_size)
{
    struct slab_page *slab = linux_compatibility_pages_allocate(1);
    if (!slab)
        return NULL;
    unsigned int first_offset = round_up((unsigned int)sizeof(struct slab_page), object_size);
    slab->magic = SLAB_MAGIC;
    slab->object_size = object_size;
    slab->object_count = (PAGE_SIZE - first_offset) / object_size;
    slab->free_count = slab->object_count;
    slab->free_list = NULL;
    for (unsigned int offset = PAGE_SIZE - object_size; offset >= first_offset; offset -= object_size) {
        struct slab_free_object *object = (struct slab_free_object *)((char *)slab + offset);
        object->next = slab->free_list;
        slab->free_list = object;
    }
    return slab;
}

static void *small_allocate(size_t size)
{
    unsigned int index = size_class_index(size);
    struct list_head *partial = &partial_slabs[index];
    if (list_empty(partial)) {
        struct slab_page *created = slab_page_create(1U << (index + SMALLEST_OBJECT_SHIFT));
        if (!created)
            return NULL;
        list_add(&created->partial_entry, partial);
    }
    struct slab_page *slab = list_first_entry(partial, struct slab_page, partial_entry);
    struct slab_free_object *object = slab->free_list;
    slab->free_list = object->next;
    if (--slab->free_count == 0)
        list_del_init(&slab->partial_entry);
    return object;
}

static void small_free(struct slab_page *slab, void *pointer)
{
    struct slab_free_object *object = pointer;
    if (slab->free_count == 0)
        list_add(&slab->partial_entry, &partial_slabs[size_class_index(slab->object_size)]);
    object->next = slab->free_list;
    slab->free_list = object;
    if (++slab->free_count == slab->object_count) {
        list_del(&slab->partial_entry);
        linux_compatibility_pages_free(slab, 1);
    }
}

static struct large_allocation *large_find(const void *address)
{
    struct large_allocation *allocation;
    list_for_each_entry(allocation, &large_allocations, entry)
        if (allocation->address == address)
            return allocation;
    return NULL;
}

static void *large_allocate(size_t size)
{
    struct large_allocation *record = small_allocate(sizeof(*record));
    if (!record)
        return NULL;
    record->page_count = PAGE_ALIGN(size) >> PAGE_SHIFT;
    record->address = linux_compatibility_pages_allocate(record->page_count);
    if (!record->address) {
        small_free((struct slab_page *)((unsigned long)record & PAGE_MASK), record);
        return NULL;
    }
    list_add(&record->entry, &large_allocations);
    return record->address;
}

void *linux_compatibility_kmalloc(size_t size, gfp_t flags)
{
    unsigned long irq_flags;
    void *pointer;
    if (size == 0)
        return ZERO_SIZE_PTR;
    spin_lock_irqsave(&allocator_lock, irq_flags);
    if (!partial_slabs_ready) {
        for (unsigned int index = 0; index < SIZE_CLASS_COUNT; index++)
            INIT_LIST_HEAD(&partial_slabs[index]);
        partial_slabs_ready = true;
    }
    pointer = size <= (1UL << LARGEST_OBJECT_SHIFT) ? small_allocate(size) : large_allocate(size);
    spin_unlock_irqrestore(&allocator_lock, irq_flags);
    if (pointer && (flags & __GFP_ZERO))
        memset(pointer, 0, size);
    return pointer;
}

void linux_compatibility_kfree(const void *pointer)
{
    unsigned long irq_flags;
    if (ZERO_OR_NULL_PTR(pointer))
        return;
    spin_lock_irqsave(&allocator_lock, irq_flags);
    if (offset_in_page(pointer)) {
        small_free((struct slab_page *)((unsigned long)pointer & PAGE_MASK), (void *)pointer);
    } else {
        struct large_allocation *record = large_find(pointer);
        if (record) {
            list_del(&record->entry);
            linux_compatibility_pages_free(record->address, record->page_count);
            small_free((struct slab_page *)((unsigned long)record & PAGE_MASK), record);
        }
    }
    spin_unlock_irqrestore(&allocator_lock, irq_flags);
}

size_t ksize(const void *pointer)
{
    if (ZERO_OR_NULL_PTR(pointer))
        return 0;
    if (offset_in_page(pointer))
        return ((const struct slab_page *)((unsigned long)pointer & PAGE_MASK))->object_size;
    unsigned long irq_flags;
    spin_lock_irqsave(&allocator_lock, irq_flags);
    struct large_allocation *record = large_find(pointer);
    size_t size = record ? record->page_count << PAGE_SHIFT : 0;
    spin_unlock_irqrestore(&allocator_lock, irq_flags);
    return size;
}

void *krealloc(const void *pointer, size_t size, gfp_t flags)
{
    if (size == 0) {
        kfree(pointer);
        return ZERO_SIZE_PTR;
    }
    size_t old_size = ksize(pointer);
    if (old_size >= size)
        return (void *)pointer;
    void *resized = kmalloc(size, flags);
    if (resized && old_size) {
        memcpy(resized, pointer, old_size);
        kfree(pointer);
    }
    return resized;
}

void *vmalloc(unsigned long size)
{
    return kmalloc(size, GFP_KERNEL);
}

void *vzalloc(unsigned long size)
{
    return kzalloc(size, GFP_KERNEL);
}

void vfree(const void *address)
{
    kfree(address);
}

struct page *alloc_pages(gfp_t flags, unsigned int order)
{
    unsigned long address = __get_free_pages(flags, order);
    return address ? virt_to_page(address) : NULL;
}

void __free_pages(struct page *page, unsigned int order)
{
    linux_compatibility_pages_free(page_address(page), 1UL << order);
}

unsigned long __get_free_pages(gfp_t flags, unsigned int order)
{
    void *address = linux_compatibility_pages_allocate(1UL << order);
    if (address && (flags & __GFP_ZERO))
        memset(address, 0, PAGE_SIZE << order);
    return (unsigned long)address;
}

unsigned long get_zeroed_page(gfp_t flags)
{
    return __get_free_pages(flags | __GFP_ZERO, 0);
}

void free_pages(unsigned long address, unsigned int order)
{
    if (address)
        linux_compatibility_pages_free((void *)address, 1UL << order);
}

void *alloc_pages_exact(size_t size, gfp_t flags)
{
    void *address = linux_compatibility_pages_allocate(PAGE_ALIGN(size) >> PAGE_SHIFT);
    if (address && (flags & __GFP_ZERO))
        memset(address, 0, PAGE_ALIGN(size));
    return address;
}

void free_pages_exact(void *address, size_t size)
{
    linux_compatibility_pages_free(address, PAGE_ALIGN(size) >> PAGE_SHIFT);
}

struct kmem_cache *kmem_cache_create(const char *name, unsigned int size, unsigned int align,
                                     unsigned int flags, void (*constructor)(void *object))
{
    (void)flags;
    struct kmem_cache *cache = kmalloc(sizeof(*cache), GFP_KERNEL);
    if (!cache)
        return NULL;
    cache->name = name;
    cache->object_size = align > 1 ? round_up(size, align) : size;
    cache->constructor = constructor;
    return cache;
}

void kmem_cache_destroy(struct kmem_cache *cache)
{
    kfree(cache);
}

void *kmem_cache_alloc(struct kmem_cache *cache, gfp_t flags)
{
    void *object = kmalloc(cache->object_size, flags);
    if (object && cache->constructor)
        cache->constructor(object);
    return object;
}

void kmem_cache_free(struct kmem_cache *cache, void *object)
{
    (void)cache;
    kfree(object);
}
