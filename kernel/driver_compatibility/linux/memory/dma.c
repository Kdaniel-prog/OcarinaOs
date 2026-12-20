/* kernel/driver_compatibility/linux/memory/dma.c — coherent DMA memory and DMA masks (see docs/drivers/linux-driver-compatibility.md, "DMA"). */
#include <linux/dma-mapping.h>
#include <linux/dmapool.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/errno.h>
#include "driver_compatibility/linux/kernel_bridge.h"

static u64 dma_address_limit(const struct device *device, u64 mask)
{
    if (device && device->bus_dma_limit && device->bus_dma_limit < mask)
        return device->bus_dma_limit;
    return mask;
}

void *dma_alloc_attrs(struct device *dev, size_t size, dma_addr_t *dma_handle, gfp_t flags, unsigned long attributes)
{
    (void)flags;
    (void)attributes;
    /* Without a device Linux assumes 32-bit DMA (the ISA default is narrower, but nothing here needs it). */
    u64 mask = dev ? dev->coherent_dma_mask : DMA_BIT_MASK(32);
    if (!size || size > SIZE_MAX - (PAGE_SIZE - 1))
        return NULL;
    mask = dma_address_limit(dev, mask);
    if (PAGE_ALIGN(size) - 1 > mask)
        return NULL;
    void *cpu_address = linux_compatibility_dma_pages_allocate(PAGE_ALIGN(size) >> PAGE_SHIFT, mask);
    if (!cpu_address)
        return NULL;
    *dma_handle = virt_to_phys(cpu_address);
    return cpu_address;
}

void dma_free_attrs(struct device *dev, size_t size, void *cpu_address, dma_addr_t dma_handle,
                    unsigned long attributes)
{
    (void)dev;
    (void)dma_handle;
    (void)attributes;
    if (cpu_address)
        linux_compatibility_pages_free(cpu_address, PAGE_ALIGN(size) >> PAGE_SHIFT);
}

int dma_set_mask(struct device *dev, u64 mask)
{
    if (!dev->dma_mask || mask < DMA_BIT_MASK(32))
        return -EIO;
    *dev->dma_mask = mask;
    return 0;
}

int dma_set_coherent_mask(struct device *dev, u64 mask)
{
    if (mask < DMA_BIT_MASK(32))
        return -EIO;
    dev->coherent_dma_mask = mask;
    return 0;
}

/* Identity mapping: no IOMMU and no bounce buffers, so the bus address is the physical address. */
dma_addr_t dma_map_page_attrs(struct device *dev, struct page *page, size_t offset, size_t size,
                              enum dma_data_direction direction, unsigned long attributes)
{
    (void)attributes;
    if (!dev || !page || !size || !valid_dma_direction(direction))
        return DMA_MAPPING_ERROR;
    dma_addr_t limit = dma_address_limit(dev, dev->dma_mask ? *dev->dma_mask : DMA_BIT_MASK(32));
    dma_addr_t base = page_to_phys(page);
    if (base > limit || offset > limit - base || size - 1 > limit - base - offset)
        return DMA_MAPPING_ERROR;
    return base + offset;
}

void dma_unmap_page_attrs(struct device *dev, dma_addr_t address, size_t size, enum dma_data_direction direction,
                          unsigned long attributes)
{
    (void)dev;
    (void)address;
    (void)size;
    (void)direction;
    (void)attributes;
}

/* Device memory (another device's BAR, for peer-to-peer) is reached at its physical address too. */
dma_addr_t dma_map_resource(struct device *dev, phys_addr_t physical_address, size_t size,
                            enum dma_data_direction direction, unsigned long attributes)
{
    (void)attributes;
    if (!dev || !size || !valid_dma_direction(direction))
        return DMA_MAPPING_ERROR;
    dma_addr_t limit = dma_address_limit(dev, dev->dma_mask ? *dev->dma_mask : DMA_BIT_MASK(32));
    return physical_address > limit || size - 1 > limit - physical_address ? DMA_MAPPING_ERROR : physical_address;
}

void dma_unmap_resource(struct device *dev, dma_addr_t address, size_t size, enum dma_data_direction direction,
                        unsigned long attributes)
{
    dma_unmap_page_attrs(dev, address, size, direction, attributes);
}

size_t dma_max_mapping_size(struct device *dev)
{
    (void)dev;
    return SIZE_MAX;
}

/* Direct mapping needs no allocation. Validate the entire list before publishing any DMA address. */
static int map_segments(struct device *device, struct scatterlist *segments, unsigned int count,
                        enum dma_data_direction direction)
{
    if (!device || !count || !valid_dma_direction(direction))
        return -EINVAL;
    unsigned int maximum = dma_get_max_seg_size(device);
    dma_addr_t boundary = dma_get_seg_boundary(device);
    struct scatterlist *segment;
    unsigned int index;
    for_each_sg(segments, segment, count, index) {
        if (!segment || !sg_page(segment) || !segment->length || segment->length > maximum)
            return -EINVAL;
        dma_addr_t address = dma_map_page_attrs(device, sg_page(segment), segment->offset, segment->length,
                                               direction, 0);
        if (address == DMA_MAPPING_ERROR || ((address ^ (address + segment->length - 1)) & ~boundary))
            return -EIO;
    }
    for_each_sg(segments, segment, count, index) {
        sg_dma_address(segment) = page_to_phys(sg_page(segment)) + segment->offset;
        sg_dma_len(segment) = segment->length;
    }
    return 0;
}

unsigned int dma_map_sg_attrs(struct device *dev, struct scatterlist *sg, int count, enum dma_data_direction direction,
                              unsigned long attributes)
{
    (void)attributes;
    if (count <= 0 || map_segments(dev, sg, count, direction))
        return 0;
    return count;
}

int dma_map_sgtable(struct device *dev, struct sg_table *table, enum dma_data_direction direction,
                    unsigned long attributes)
{
    (void)attributes;
    if (!table || table->orig_nents > INT_MAX)
        return -EINVAL;
    int result = map_segments(dev, table->sgl, table->orig_nents, direction);
    if (!result)
        table->nents = table->orig_nents;
    return result;
}

void dma_unmap_sg_attrs(struct device *dev, struct scatterlist *sg, int count, enum dma_data_direction direction,
                        unsigned long attributes)
{
    struct scatterlist *segment;
    int index;
    for_each_sg(sg, segment, count, index)
        dma_unmap_page_attrs(dev, sg_dma_address(segment), sg_dma_len(segment), direction, attributes);
}

struct dmam_allocation {
    struct device *dev;
    size_t         size;
    void          *cpu_address;
    dma_addr_t     dma_handle;
    unsigned long  attributes;
};

static void dmam_allocation_release(void *data)
{
    struct dmam_allocation *allocation = data;
    dma_free_attrs(allocation->dev, allocation->size, allocation->cpu_address, allocation->dma_handle,
                   allocation->attributes);
}

void *dmam_alloc_attrs(struct device *dev, size_t size, dma_addr_t *dma_handle, gfp_t flags, unsigned long attributes)
{
    struct dmam_allocation *allocation = devm_kzalloc(dev, sizeof(*allocation), GFP_KERNEL);
    if (!allocation)
        return NULL;
    void *cpu_address = dma_alloc_attrs(dev, size, dma_handle, flags, attributes);
    if (!cpu_address) {
        devm_kfree(dev, allocation);
        return NULL;
    }
    allocation->dev = dev;
    allocation->size = size;
    allocation->cpu_address = cpu_address;
    allocation->dma_handle = *dma_handle;
    allocation->attributes = attributes;
    if (devm_add_action_or_reset(dev, dmam_allocation_release, allocation))
        return NULL;
    return cpu_address;
}

/* A free block holds its own list link and bus address, so allocation and free are O(1). */
struct dma_block {
    struct dma_block *next;
    dma_addr_t        dma_handle;
};

struct dma_page {
    struct list_head entry;
    void            *cpu_address;
    dma_addr_t       dma_handle;
};

struct dma_pool {
    struct device    *dev;
    size_t            size;         /* block size, rounded up to the alignment */
    size_t            allocation;   /* bytes of one coherent allocation */
    size_t            boundary;     /* no block crosses a multiple of this power of two */
    struct dma_block *free_blocks;
    struct list_head  pages;
};

struct dma_pool *dma_pool_create_node(const char *name, struct device *dev, size_t size, size_t align, size_t boundary,
                                      int node)
{
    (void)name;
    (void)node;
    if (!size || size > INT_MAX)
        return NULL;
    if (!align)
        align = 1;
    else if (!is_power_of_2(align))
        return NULL;
    size = ALIGN(max(size, sizeof(struct dma_block)), align);
    size_t allocation = max(size, (size_t)PAGE_SIZE);
    if (!boundary)
        boundary = allocation;
    else if (boundary < size || !is_power_of_2(boundary))
        return NULL;
    struct dma_pool *pool = kzalloc(sizeof(*pool), GFP_KERNEL);
    if (!pool)
        return NULL;
    pool->dev = dev;
    pool->size = size;
    pool->allocation = allocation;
    pool->boundary = min(boundary, allocation);
    INIT_LIST_HEAD(&pool->pages);
    return pool;
}

void dma_pool_destroy(struct dma_pool *pool)
{
    struct dma_page *page, *next;
    if (!pool)
        return;
    list_for_each_entry_safe(page, next, &pool->pages, entry) {
        dma_free_attrs(pool->dev, pool->allocation, page->cpu_address, page->dma_handle, 0);
        kfree(page);
    }
    kfree(pool);
}

static void dma_pool_release(void *data)
{
    dma_pool_destroy(data);
}

struct dma_pool *dmam_pool_create(const char *name, struct device *dev, size_t size, size_t align, size_t boundary)
{
    struct dma_pool *pool = dma_pool_create(name, dev, size, align, boundary);
    if (pool && devm_add_action_or_reset(dev, dma_pool_release, pool))
        return NULL;
    return pool;
}

/* Carves a fresh coherent allocation into blocks that respect the boundary. */
static bool dma_pool_grow(struct dma_pool *pool, gfp_t flags)
{
    struct dma_page *page = kmalloc(sizeof(*page), flags & ~__GFP_ZERO);
    if (!page)
        return false;
    page->cpu_address = dma_alloc_attrs(pool->dev, pool->allocation, &page->dma_handle, flags, 0);
    if (!page->cpu_address) {
        kfree(page);
        return false;
    }
    list_add(&page->entry, &pool->pages);
    for (size_t offset = 0; offset + pool->size <= pool->allocation; offset += pool->size) {
        if ((offset & ~(pool->boundary - 1)) != ((offset + pool->size - 1) & ~(pool->boundary - 1))) {
            offset = ALIGN(offset, pool->boundary) - pool->size;
            continue;
        }
        struct dma_block *block = page->cpu_address + offset;
        block->dma_handle = page->dma_handle + offset;
        block->next = pool->free_blocks;
        pool->free_blocks = block;
    }
    return true;
}

void *dma_pool_alloc(struct dma_pool *pool, gfp_t flags, dma_addr_t *dma_handle)
{
    if (!pool->free_blocks && !dma_pool_grow(pool, flags))
        return NULL;
    struct dma_block *block = pool->free_blocks;
    pool->free_blocks = block->next;
    *dma_handle = block->dma_handle;
    if (flags & __GFP_ZERO)
        memset(block, 0, pool->size);
    return block;
}

void dma_pool_free(struct dma_pool *pool, void *cpu_address, dma_addr_t dma_handle)
{
    struct dma_block *block = cpu_address;
    block->dma_handle = dma_handle;
    block->next = pool->free_blocks;
    pool->free_blocks = block;
}
