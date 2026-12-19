/* kernel/driver_compatibility/linux/memory/memory.c — kmalloc size classes, vmalloc and slab caches (see docs/drivers/linux-driver-compatibility.md). */
#include <linux/slab.h>
#include <linux/gfp.h>
#include <linux/mm.h>
#include <linux/vmalloc.h>
#include <linux/string.h>
#include <linux/uio.h>
#include <linux/bug.h>
#include "driver_compatibility/linux/kernel_bridge.h"
#include "driver_compatibility/linux/internal.h"

/* Small objects carry their size in front, so ksize and krealloc work on the kernel heap (see docs/drivers/linux-driver-compatibility.md). */
#define SMALL_OBJECT_HEADER     16
#define SMALL_OBJECT_LIMIT      (2016 - SMALL_OBJECT_HEADER)   /* kernel heap slab limit (docs/kernel/memory.md) */

unsigned long page_offset_base;
unsigned long phys_base;
unsigned long vmemmap_base;
kmem_buckets kmalloc_caches[NR_KMALLOC_TYPES];

struct kmem_cache {
    const char  *name;
    unsigned int object_size;
    void       (*constructor)(void *object);
};

void linux_compatibility_memory_initialize(void)
{
    page_offset_base = linux_compatibility_direct_map_offset();
    phys_base = linux_compatibility_kernel_physical_base();
    vmemmap_base = linux_compatibility_vmemmap_base();
    linux_compatibility_reclaim_register();
}

void si_meminfo(struct sysinfo *information)
{
    unsigned long total_pages, free_pages;
    linux_compatibility_memory_pages(&total_pages, &free_pages);
    *information = (struct sysinfo){ .totalram = total_pages, .freeram = free_pages, .mem_unit = PAGE_SIZE };
}

static void *small_allocate(size_t size)
{
    size_t *header = linux_compatibility_heap_allocate(size + SMALL_OBJECT_HEADER);
    if (!header)
        return NULL;
    *header = size;
    return (char *)header + SMALL_OBJECT_HEADER;
}

static bool is_large(const void *pointer)
{
    return !offset_in_page(pointer) && linux_compatibility_block_pages(pointer);
}

void *__kmalloc_noprof(size_t size, gfp_t flags)
{
    if (size == 0)
        return ZERO_SIZE_PTR;
    void *pointer = size <= SMALL_OBJECT_LIMIT ? small_allocate(size)
                                               : linux_compatibility_block_allocate(PAGE_ALIGN(size) >> PAGE_SHIFT);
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

void *kvmemdup(const void *source, size_t length, gfp_t flags)
{
    void *copy = kvmalloc(length, flags);
    if (copy)
        memcpy(copy, source, length);
    return copy;
}

void kfree(const void *pointer)
{
    if (ZERO_OR_NULL_PTR(pointer))
        return;
    if (is_large(pointer))
        linux_compatibility_block_free((void *)pointer);
    else
        linux_compatibility_heap_free((char *)pointer - SMALL_OBJECT_HEADER);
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
    if (is_large(pointer))
        return linux_compatibility_block_pages(pointer) << PAGE_SHIFT;
    return *(const size_t *)((const char *)pointer - SMALL_OBJECT_HEADER);
}

size_t kmalloc_size_roundup(size_t size)
{
    return size <= SMALL_OBJECT_LIMIT ? size : PAGE_ALIGN(size);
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

pteval_t __default_kernel_pte_mask = ~0ULL;

/* vmap borrows the caller's pages with PAGE_KERNEL's rights; only the memory type (write-combining for TTM) may differ. */
void *vmap(struct page **pages, unsigned int count, unsigned long flags, pgprot_t protection)
{
    unsigned long memory_type = pgprot_val(protection) & _PAGE_CACHE_MASK;
    if (!pages || !count || (flags & ~VM_MAP) ||
        (pgprot_val(protection) & ~_PAGE_CACHE_MASK) != (pgprot_val(PAGE_KERNEL) & ~_PAGE_CACHE_MASK))
        return NULL;
    unsigned long *frames = kmalloc_array(count, sizeof(*frames), GFP_KERNEL);
    if (!frames)
        return NULL;
    void *mapping = NULL;
    for (unsigned int index = 0; index < count; index++) {
        if (!pages[index])
            goto out;
        frames[index] = page_to_phys(pages[index]);
    }
    mapping = linux_compatibility_map_frames(frames, count, memory_type);
out:
    kfree(frames);
    return mapping;
}

void vunmap(const void *address)
{
    if (address && linux_compatibility_mapped_frame(address))
        linux_compatibility_unmap_mmio((volatile void *)address);
}

bool is_vmalloc_addr(const void *address)
{
    return linux_compatibility_mapped_frame(address) != 0;
}

struct page *vmalloc_to_page(const void *address)
{
    unsigned long frame = linux_compatibility_mapped_frame(address);
    return frame ? pfn_to_page(frame >> PAGE_SHIFT) : virt_to_page(address);
}

int is_vmalloc_or_module_addr(const void *address)
{
    return is_vmalloc_addr(address);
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

/* CONFIG_SMP=n: a per-CPU object is one plain allocation and this_cpu accessors need no segment prefix. */
void __percpu *pcpu_alloc_noprof(size_t size, size_t align, bool reserved, gfp_t flags)
{
    (void)reserved;
    if (align <= ARCH_KMALLOC_MINALIGN * 2)
        return (void __percpu *)kzalloc(size, flags);
    WARN_ON_ONCE(align > PAGE_SIZE);
    return (void __percpu *)kzalloc(max_t(size_t, size, SMALL_OBJECT_LIMIT + 1), flags);   // a page block, freed by kfree()
}

void free_percpu(void __percpu *pointer)
{
    kfree((void __force *)pointer);
}
