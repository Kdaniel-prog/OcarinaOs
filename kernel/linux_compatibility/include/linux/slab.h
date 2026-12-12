/* linux/slab.h — kmalloc and slab caches over OcarinaOs pages (see docs/drivers/linux-driver-compatibility.md). */
#pragma once
#include <linux/types.h>
#include <linux/gfp.h>
#include <linux/overflow.h>

#define ZERO_SIZE_PTR        ((void *)16)
#define ZERO_OR_NULL_PTR(pointer) ((unsigned long)(pointer) <= (unsigned long)ZERO_SIZE_PTR)
#define KMALLOC_MAX_SIZE     (1UL << 30)
#define SLAB_HWCACHE_ALIGN   0x00002000u
#define SLAB_PANIC           0x00040000u
#define SLAB_ACCOUNT         0x04000000u
#define SLAB_RECLAIM_ACCOUNT 0x00020000u

struct kmem_cache;

void *linux_compatibility_kmalloc(size_t size, gfp_t flags);
void  linux_compatibility_kfree(const void *pointer);
void *krealloc(const void *pointer, size_t size, gfp_t flags);
size_t ksize(const void *pointer);

static inline void *kmalloc(size_t size, gfp_t flags)
{
    return linux_compatibility_kmalloc(size, flags);
}

static inline void kfree(const void *pointer)
{
    linux_compatibility_kfree(pointer);
}

static inline void *kzalloc(size_t size, gfp_t flags)
{
    return kmalloc(size, flags | __GFP_ZERO);
}

static inline void *kmalloc_array(size_t count, size_t size, gfp_t flags)
{
    return kmalloc(size_mul(count, size), flags);
}

static inline void *kcalloc(size_t count, size_t size, gfp_t flags)
{
    return kmalloc_array(count, size, flags | __GFP_ZERO);
}

static inline void *krealloc_array(void *pointer, size_t count, size_t size, gfp_t flags)
{
    return krealloc(pointer, size_mul(count, size), flags);
}

#define kmalloc_node(size, flags, node)     kmalloc(size, flags)
#define kzalloc_node(size, flags, node)     kzalloc(size, flags)
#define kvmalloc(size, flags)               kmalloc(size, flags)
#define kvzalloc(size, flags)               kzalloc(size, flags)
#define kvcalloc(count, size, flags)        kcalloc(count, size, flags)
#define kvmalloc_array(count, size, flags)  kmalloc_array(count, size, flags)
#define kvfree(pointer)                     kfree(pointer)
#define kfree_sensitive(pointer)            kfree(pointer)

struct kmem_cache *kmem_cache_create(const char *name, unsigned int size, unsigned int align,
                                     unsigned int flags, void (*constructor)(void *object));
void  kmem_cache_destroy(struct kmem_cache *cache);
void *kmem_cache_alloc(struct kmem_cache *cache, gfp_t flags);
void  kmem_cache_free(struct kmem_cache *cache, void *object);

static inline void *kmem_cache_zalloc(struct kmem_cache *cache, gfp_t flags)
{
    return kmem_cache_alloc(cache, flags | __GFP_ZERO);
}

#define KMEM_CACHE(structure, flags) \
    kmem_cache_create(#structure, sizeof(struct structure), __alignof__(struct structure), flags, NULL)
