/* Cached TTM system pages. The caller holds the object's reservation while changing its backing. */
#include <drm/ttm/ttm_bo.h>
#include <drm/ttm/ttm_device.h>
#include <drm/ttm/ttm_tt.h>
#include <linux/dma-mapping.h>
#include <linux/iosys-map.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include "graphics_backing.h"
#include "driver_compatibility/linux/kernel_bridge.h"

static void backing_pages_release(struct ttm_pool *pool, struct ttm_tt *table, unsigned int count)
{
    while (count) {
        unsigned int index = --count;
        if (table->dma_address) {
            dma_unmap_page(pool->dev, table->dma_address[index], PAGE_SIZE, DMA_BIDIRECTIONAL);
            table->dma_address[index] = 0;
        }
        __free_page(table->pages[index]);
        table->pages[index] = NULL;
    }
}

static int allocate_pages(struct ttm_pool *pool, struct ttm_tt *table)
{
    if (!table->pages || !table->num_pages)
        return -EINVAL;
    if (pool->use_dma_alloc || (table->dma_address && (!pool->dev || !pool->dev->dma_mask)))
        return -EOPNOTSUPP;
    gfp_t flags = GFP_KERNEL | __GFP_ZERO;
    if (pool->use_dma32)
        flags |= GFP_DMA32;
    for (unsigned int index = 0; index < table->num_pages; index++) {
        struct page *page = alloc_page(flags);
        if (!page) {
            backing_pages_release(pool, table, index);
            return -ENOMEM;
        }
        if (table->dma_address) {
            dma_addr_t address = dma_map_page(pool->dev, page, 0, PAGE_SIZE, DMA_BIDIRECTIONAL);
            if (dma_mapping_error(pool->dev, address)) {
                __free_page(page);
                backing_pages_release(pool, table, index);
                return -EIO;
            }
            table->dma_address[index] = address;
        }
        table->pages[index] = page;
    }
    return 0;
}

int ttm_tt_populate(struct ttm_device *device, struct ttm_tt *table, struct ttm_operation_ctx *context)
{
    if (!table)
        return -EINVAL;
    if (ttm_tt_is_populated(table))
        return 0;
    if (ttm_tt_is_swapped(table) || table->backup || table->swap_storage)
        return -EOPNOTSUPP;
    int result;
    if (device->funcs->ttm_tt_populate) {
        if (!device->funcs->ttm_tt_unpopulate)
            return -EOPNOTSUPP;
        result = device->funcs->ttm_tt_populate(device, table, context);
    } else {
        if (table->caching != ttm_cached || (table->page_flags & ~TTM_TT_FLAG_ZERO_ALLOC))
            return -EOPNOTSUPP;
        result = allocate_pages(&device->pool, table);
    }
    if (!result)
        table->page_flags |= TTM_TT_FLAG_PRIV_POPULATED;
    return result;
}

void ttm_tt_unpopulate(struct ttm_device *device, struct ttm_tt *table)
{
    if (!table || !ttm_tt_is_populated(table))
        return;
    if (device->funcs->ttm_tt_populate)
        device->funcs->ttm_tt_unpopulate(device, table);
    else
        backing_pages_release(&device->pool, table, table->num_pages);
    table->page_flags &= ~TTM_TT_FLAG_PRIV_POPULATED;
}

void ttm_tt_fini(struct ttm_tt *table)
{
    if (WARN_ON(ttm_tt_is_populated(table) || ttm_tt_is_swapped(table) || table->backup || table->swap_storage))
        return;
    if (table->pages)
        kvfree(table->pages);
    else
        kvfree(table->dma_address);
    table->pages = NULL;
    table->dma_address = NULL;
}

void ttm_bo_tt_destroy(struct ttm_buffer_object *object)
{
    struct ttm_tt *table = object->ttm;
    if (!table)
        return;
    ttm_tt_unpopulate(object->bdev, table);
    ttm_tt_destroy(object->bdev, table);
    object->ttm = NULL;
}

int ttm_bo_populate(struct ttm_buffer_object *object, struct ttm_operation_ctx *context)
{
    return ttm_tt_populate(object->bdev, object->ttm, context);
}

pgprot_t ttm_prot_from_caching(enum ttm_caching caching, pgprot_t protection)
{
    unsigned long flags = pgprot_val(protection) & ~_PAGE_CACHE_MASK;
    if (caching == ttm_write_combined)
        flags |= _PAGE_PAT | _PAGE_PWT;
    else if (caching == ttm_uncached)
        flags |= _PAGE_PCD | _PAGE_PWT;
    return __pgprot(flags);
}

/* TTM's write-back ioremap is safe only for RAM already mapped write-back by the kernel. */
void __iomem *ioremap_cache(resource_size_t address, unsigned long size)
{
    if (!size || address > U64_MAX - size || size > U64_MAX - offset_in_page(address) - (PAGE_SIZE - 1))
        return NULL;
    unsigned long count = PFN_UP(size + offset_in_page(address));
    if (count > UINT_MAX)
        return NULL;
    unsigned long *frames = kmalloc_array(count, sizeof(*frames), GFP_KERNEL);
    if (!frames)
        return NULL;
    for (unsigned long index = 0; index < count; index++)
        frames[index] = (address & PAGE_MASK) + index * PAGE_SIZE;
    void *base = linux_compatibility_map_frames(frames, count);
    kfree(frames);
    return base ? (unsigned char __iomem *)base + offset_in_page(address) : NULL;
}

static bool check_aliases(struct ttm_buffer_object *object)
{
    struct iosys_map whole = {0};
    struct ttm_bo_kmap_obj part = {0};
    if (ttm_bo_vmap(object, &whole))
        return false;
    bool valid = false;
    if (!whole.is_iomem && !ttm_bo_kmap(object, 1, 1, &part)) {
        unsigned char *view = whole.vaddr;
        unsigned char *page = part.virtual;
        valid = !view[PAGE_SIZE] && !page[PAGE_SIZE - 1];
        page[0] = 0x6d;
        view[2 * PAGE_SIZE - 1] = 0x83;
        valid = valid && view[PAGE_SIZE] == 0x6d && page[PAGE_SIZE - 1] == 0x83 &&
                vmalloc_to_page(view + PAGE_SIZE) == object->ttm->pages[1];
        ttm_bo_kunmap(&part);
    }
    ttm_bo_vunmap(object, &whole);
    return valid && iosys_map_is_null(&whole);
}

static bool check_dma_segments(struct device *device, struct page *page)
{
    struct device_dma_parameters parameters = { .max_segment_size = 512 };
    struct scatterlist segments[2];
    struct sg_table table = { .sgl = segments, .orig_nents = ARRAY_SIZE(segments) };
    dma_addr_t base = page_to_phys(page);
    sg_init_table(segments, ARRAY_SIZE(segments));
    sg_set_page(&segments[0], page, 128, 0);
    sg_set_page(&segments[1], page, 512, 256);
    sg_dma_address(&segments[0]) = DMA_MAPPING_ERROR;

    device->dma_parms = &parameters;
    device->bus_dma_limit = base + 766;
    bool valid = dma_map_sgtable(device, &table, DMA_BIDIRECTIONAL, 0) == -EIO &&
                 !table.nents && sg_dma_address(&segments[0]) == DMA_MAPPING_ERROR;
    device->bus_dma_limit++;
    parameters.segment_boundary_mask = 511;
    valid = valid && !dma_map_sg(device, segments, ARRAY_SIZE(segments), DMA_BIDIRECTIONAL);
    parameters.segment_boundary_mask = 0;
    parameters.max_segment_size = 511;
    valid = valid && dma_map_sgtable(device, &table, DMA_BIDIRECTIONAL, 0) == -EINVAL;
    parameters.max_segment_size = 512;
    if (dma_map_sgtable(device, &table, DMA_BIDIRECTIONAL, 0)) {
        valid = false;
    } else {
        valid = valid && table.nents == 2 && sg_dma_address(&segments[0]) == base &&
                sg_dma_address(&segments[1]) == base + 256 && sg_dma_len(&segments[1]) == 512;
        dma_unmap_sgtable(device, &table, DMA_BIDIRECTIONAL, 0);
    }
    device->dma_parms = NULL;
    device->bus_dma_limit = 0;
    return valid && dma_mapping_error(device, dma_map_page(device, page, SIZE_MAX, 2, DMA_TO_DEVICE));
}

static bool check_dma_pages(struct ttm_buffer_object *object)
{
    struct ttm_tt table = {0};
    struct ttm_operation_ctx context = {0};
    struct ttm_device *device = object->bdev;
    struct device *dev = kzalloc(sizeof(*dev), GFP_KERNEL);
    if (!dev)
        return false;
    bool valid = false;
    if (!ttm_sg_tt_init(&table, object, TTM_TT_FLAG_ZERO_ALLOC, ttm_cached)) {
        u64 mask = 0;
        dev->dma_mask = &mask;
        device->pool.dev = dev;
        valid = ttm_tt_populate(device, &table, &context) == -EIO && !ttm_tt_is_populated(&table);
        mask = DMA_BIT_MASK(64);
        valid = valid && check_dma_segments(dev, object->ttm->pages[0]);
        valid = valid && !ttm_tt_populate(device, &table, &context);
        for (unsigned int i = 0; valid && i < table.num_pages; i++)
            valid = table.pages[i] && table.dma_address[i] == page_to_phys(table.pages[i]);
        ttm_tt_unpopulate(device, &table);
        for (unsigned int i = 0; valid && i < table.num_pages; i++)
            valid = !table.pages[i] && !table.dma_address[i];
        device->pool.dev = NULL;
        ttm_tt_fini(&table);
    }
    kfree(dev);
    return valid;
}

static struct ttm_tt *cached_table_create(struct ttm_buffer_object *object, uint32_t flags)
{
    struct ttm_tt *table = kzalloc(sizeof(*table), GFP_KERNEL);
    if (!table)
        return NULL;
    if (ttm_tt_init(table, object, flags, ttm_cached, 0)) {
        kfree(table);
        return NULL;
    }
    return table;
}

static void cached_table_destroy(struct ttm_device *device, struct ttm_tt *table)
{
    (void)device;
    ttm_tt_fini(table);
    kfree(table);
}

static bool check_table_lifetime(struct ttm_buffer_object *object)
{
    if (ttm_tt_create(object, true))
        return false;
    struct ttm_tt *table = object->ttm;
    bool valid = (table->page_flags & TTM_TT_FLAG_ZERO_ALLOC) &&
                 !ttm_tt_create(object, false) && object->ttm == table &&
                 check_aliases(object) && check_dma_pages(object);
    ttm_tt_unpopulate(object->bdev, table);
    valid = valid && !ttm_tt_is_populated(table) && check_aliases(object);
    ttm_bo_tt_destroy(object);
    valid = valid && !object->ttm;
    ttm_bo_tt_destroy(object);
    valid = valid && !ttm_tt_create(object, true) && check_aliases(object);
    ttm_bo_tt_destroy(object);
    return valid && !object->ttm;
}

bool graphics_backing_test(struct ttm_buffer_object *object)
{
    static const struct ttm_device_funcs backend = {
        .ttm_tt_create = cached_table_create,
        .ttm_tt_destroy = cached_table_destroy,
    };
    const struct ttm_device_funcs *previous = object->bdev->funcs;
    struct dma_resv reservation;
    dma_resv_init(&reservation);
    object->base.resv = &reservation;
    object->bdev->funcs = &backend;
    bool valid = false;
    if (!dma_resv_lock(&reservation, NULL)) {
        valid = check_table_lifetime(object);
        dma_resv_unlock(&reservation);
    }
    object->bdev->funcs = previous;
    object->base.resv = NULL;
    dma_resv_fini(&reservation);
    return valid;
}
