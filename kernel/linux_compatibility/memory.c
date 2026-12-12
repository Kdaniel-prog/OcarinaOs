/* kernel/linux_compatibility/memory.c — kmalloc size classes, page allocation, vmalloc and slab caches (see docs/drivers/linux-driver-compatibility.md). */
#include <linux/slab.h>
#include <linux/gfp.h>
#include <linux/mm.h>
#include <linux/vmalloc.h>
#include <linux/list.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/uio.h>
#include <linux/bug.h>
#include "kernel_bridge.h"
#include "internal.h"

#define SMALLEST_OBJECT_SHIFT   4
#define LARGEST_OBJECT_SHIFT    11
#define SIZE_CLASS_COUNT        (LARGEST_OBJECT_SHIFT - SMALLEST_OBJECT_SHIFT + 1)
/* Linux's default; struct page pointers are arithmetic handles until a driver needs a real page array. */
#define VMEMMAP_DEFAULT_BASE    0xffffea0000000000UL

unsigned long page_offset_base;
unsigned long phys_base;
unsigned long vmemmap_base = VMEMMAP_DEFAULT_BASE;
kmem_buckets kmalloc_caches[NR_KMALLOC_TYPES];

struct slab_free_object {
    struct slab_free_object *next;
};

struct slab_page {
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
static LIST_HEAD(large_allocations);

void linux_compatibility_memory_initialize(void)
{
    page_offset_base = linux_compatibility_direct_map_offset();
    phys_base = linux_compatibility_kernel_physical_base();
    for (unsigned int index = 0; index < SIZE_CLASS_COUNT; index++)
        INIT_LIST_HEAD(&partial_slabs[index]);
}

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

/* Every Linux caller holds the kernel lock, so the allocator lists need no lock of their own. */
void *__kmalloc_noprof(size_t size, gfp_t flags)
{
    if (size == 0)
        return ZERO_SIZE_PTR;
    void *pointer = size <= (1UL << LARGEST_OBJECT_SHIFT) ? small_allocate(size) : large_allocate(size);
    if (pointer && (flags & __GFP_ZERO))
        memset(pointer, 0, size);
    return pointer;
}

void *__kmalloc_node_noprof(size_t size, gfp_t flags, int node)
{
    (void)node;
    return __kmalloc_noprof(size, flags);
}

void *__kmalloc_cache_noprof(struct kmem_cache *cache, gfp_t flags, size_t size)
{
    (void)cache;
    return __kmalloc_noprof(size, flags);
}

void *__kmalloc_cache_node_noprof(struct kmem_cache *cache, gfp_t flags, int node, size_t size)
{
    (void)cache;
    (void)node;
    return __kmalloc_noprof(size, flags);
}

void *__kmalloc_large_noprof(size_t size, gfp_t flags)
{
    return __kmalloc_noprof(size, flags);
}

void *__kmalloc_large_node_noprof(size_t size, gfp_t flags, int node)
{
    (void)node;
    return __kmalloc_noprof(size, flags);
}

void *__kmalloc_node_track_caller_noprof(size_t size, gfp_t flags, int node, unsigned long caller)
{
    (void)node;
    (void)caller;
    return __kmalloc_noprof(size, flags);
}

void *__kvmalloc_node_noprof(size_t size, unsigned long align, gfp_t flags, int node)
{
    (void)align;
    (void)node;
    return __kmalloc_noprof(size, flags);
}

void kfree(const void *pointer)
{
    if (ZERO_OR_NULL_PTR(pointer))
        return;
    if (offset_in_page(pointer)) {
        small_free((struct slab_page *)((unsigned long)pointer & PAGE_MASK), (void *)pointer);
        return;
    }
    struct large_allocation *record = large_find(pointer);
    if (record) {
        list_del(&record->entry);
        linux_compatibility_pages_free(record->address, record->page_count);
        small_free((struct slab_page *)((unsigned long)record & PAGE_MASK), record);
    }
}

void kvfree(const void *pointer)
{
    kfree(pointer);
}

void kfree_sensitive(const void *pointer)
{
    if (!ZERO_OR_NULL_PTR(pointer))
        memzero_explicit((void *)pointer, ksize(pointer));
    kfree(pointer);
}

size_t ksize(const void *pointer)
{
    if (ZERO_OR_NULL_PTR(pointer))
        return 0;
    if (offset_in_page(pointer))
        return ((const struct slab_page *)((unsigned long)pointer & PAGE_MASK))->object_size;
    struct large_allocation *record = large_find(pointer);
    return record ? record->page_count << PAGE_SHIFT : 0;
}

size_t kmalloc_size_roundup(size_t size)
{
    if (size <= (1UL << SMALLEST_OBJECT_SHIFT))
        return 1UL << SMALLEST_OBJECT_SHIFT;
    if (size <= (1UL << LARGEST_OBJECT_SHIFT))
        return 1UL << (size_class_index(size) + SMALLEST_OBJECT_SHIFT);
    return PAGE_ALIGN(size);
}

void *krealloc_node_align_noprof(const void *pointer, size_t size, unsigned long align, gfp_t flags, int node)
{
    (void)align;
    (void)node;
    if (size == 0) {
        kfree(pointer);
        return ZERO_SIZE_PTR;
    }
    size_t old_size = ksize(pointer);
    if (old_size >= size)
        return (void *)pointer;
    void *resized = __kmalloc_noprof(size, flags);
    if (resized && old_size) {
        memcpy(resized, pointer, old_size);
        kfree(pointer);
    }
    return resized;
}

void *kvrealloc_node_align_noprof(const void *pointer, size_t size, unsigned long align, gfp_t flags, int node)
{
    return krealloc_node_align_noprof(pointer, size, align, flags, node);
}

/* vmalloc memory is physically contiguous here, so nothing is a vmalloc address. */
bool is_vmalloc_addr(const void *address)
{
    (void)address;
    return false;
}

struct page *vmalloc_to_page(const void *address)
{
    return virt_to_page(address);
}

int is_vmalloc_or_module_addr(const void *address)
{
    (void)address;
    return 0;
}

/* Linux code in the shim never touches user memory, so scatterlist's user-iterator paths cannot run. */
void iov_iter_advance(struct iov_iter *iterator, size_t bytes)
{
    (void)iterator;
    (void)bytes;
    WARN_ON_ONCE(1);
}

ssize_t iov_iter_extract_pages(struct iov_iter *iterator, struct page ***pages, size_t maximum_size,
                               unsigned int maximum_pages, iov_iter_extraction_t flags, size_t *offset)
{
    (void)iterator;
    (void)pages;
    (void)maximum_size;
    (void)maximum_pages;
    (void)flags;
    (void)offset;
    WARN_ON_ONCE(1);
    return -EFAULT;
}

void unpin_user_page(struct page *page)
{
    (void)page;
    WARN_ON_ONCE(1);
}

void *vmalloc_noprof(unsigned long size)
{
    return __kmalloc_noprof(size, GFP_KERNEL);
}

void *vzalloc_noprof(unsigned long size)
{
    return __kmalloc_noprof(size, GFP_KERNEL | __GFP_ZERO);
}

void *__vmalloc_noprof(unsigned long size, gfp_t flags)
{
    return __kmalloc_noprof(size, flags);
}

void vfree(const void *address)
{
    kfree(address);
}

unsigned long get_free_pages_noprof(gfp_t flags, unsigned int order)
{
    void *address = linux_compatibility_pages_allocate(1UL << order);
    if (address && (flags & __GFP_ZERO))
        memset(address, 0, PAGE_SIZE << order);
    return (unsigned long)address;
}

unsigned long get_zeroed_page_noprof(gfp_t flags)
{
    return get_free_pages_noprof(flags | __GFP_ZERO, 0);
}

struct page *__alloc_pages_noprof(gfp_t flags, unsigned int order, int preferred_node, nodemask_t *nodes)
{
    (void)preferred_node;
    (void)nodes;
    unsigned long address = get_free_pages_noprof(flags, order);
    return address ? virt_to_page(address) : NULL;
}

void __free_pages(struct page *page, unsigned int order)
{
    linux_compatibility_pages_free(page_address(page), 1UL << order);
}

void free_pages(unsigned long address, unsigned int order)
{
    if (address)
        linux_compatibility_pages_free((void *)address, 1UL << order);
}

void *alloc_pages_exact_noprof(size_t size, gfp_t flags)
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

struct kmem_cache *__kmem_cache_create_args(const char *name, unsigned int object_size, struct kmem_cache_args *arguments,
                                            slab_flags_t flags)
{
    (void)flags;
    struct kmem_cache *cache = kmalloc(sizeof(*cache), GFP_KERNEL);
    if (!cache)
        return NULL;
    cache->name = name;
    cache->object_size = arguments && arguments->align > 1 ? round_up(object_size, arguments->align) : object_size;
    cache->constructor = arguments ? arguments->ctor : NULL;
    return cache;
}

void kmem_cache_destroy(struct kmem_cache *cache)
{
    kfree(cache);
}

void *kmem_cache_alloc_noprof(struct kmem_cache *cache, gfp_t flags)
{
    void *object = __kmalloc_noprof(cache->object_size, flags);
    if (object && cache->constructor)
        cache->constructor(object);
    return object;
}

void *kmem_cache_alloc_lru_noprof(struct kmem_cache *cache, struct list_lru *lru, gfp_t flags)
{
    (void)lru;
    return kmem_cache_alloc_noprof(cache, flags);
}

void kmem_cache_free(struct kmem_cache *cache, void *object)
{
    (void)cache;
    kfree(object);
}
