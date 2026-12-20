/* kernel/driver_compatibility/linux/graphics/graphics_memory.c — boot self-test of Linux's TTM: VRAM and system moves through every page pool, eviction, swap-out. */
#include <drm/ttm/ttm_bo.h>
#include <drm/ttm/ttm_device.h>
#include <drm/ttm/ttm_placement.h>
#include <drm/ttm/ttm_range_manager.h>
#include <drm/ttm/ttm_tt.h>
#include <drm/drm_vma_manager.h>
#include <linux/dma-mapping.h>
#include <linux/iosys-map.h>
#include <linux/slab.h>
#include "driver_compatibility/linux/internal.h"

#define TEST_VRAM_ORDER   4                         /* 16 pages of RAM stand in for a VRAM aperture */
#define TEST_VRAM_PAGES   (1UL << TEST_VRAM_ORDER)
#define TEST_OBJECT_PAGES 4
#define TEST_OBJECT_BYTES (TEST_OBJECT_PAGES * PAGE_SIZE)
#define TEST_OFFSET_PAGES 1024                      /* mmap offsets of the test's device objects */

/* A TTM device whose VRAM is ordinary RAM, so moves can be checked byte by byte. */
struct test_device {
    struct ttm_device              device;
    struct device                  dev;
    struct address_space           mapping;
    struct drm_vma_offset_manager  offsets;
    struct page                   *vram;
    enum ttm_caching               caching;   /* of the system pages the next object gets */
};

static struct test_device *test_of(struct ttm_device *device)
{
    return container_of(device, struct test_device, device);
}

static struct ttm_tt *table_create(struct ttm_buffer_object *object, uint32_t flags)
{
    struct ttm_tt *table = kzalloc(sizeof(*table), GFP_KERNEL);
    if (table && ttm_tt_init(table, object, flags, test_of(object->bdev)->caching, 0)) {
        kfree(table);
        return NULL;
    }
    return table;
}

static void table_destroy(struct ttm_device *device, struct ttm_tt *table)
{
    (void)device;
    ttm_tt_fini(table);
    kfree(table);
}

static const struct ttm_place system_place = { .mem_type = TTM_PL_SYSTEM };
static const struct ttm_place vram_place = { .mem_type = TTM_PL_VRAM };
static struct ttm_placement system_placement = { .num_placement = 1, .placement = &system_place };
static struct ttm_placement vram_placement = { .num_placement = 1, .placement = &vram_place };

static void evict_flags(struct ttm_buffer_object *object, struct ttm_placement *placement)
{
    (void)object;
    *placement = system_placement;
}

/* A new object only takes its first resource; afterwards the CPU copies, as drivers without a copy engine do. */
static int object_move_backend(struct ttm_buffer_object *object, bool evict, struct ttm_operation_ctx *context,
                               struct ttm_resource *resource, struct ttm_place *hop)
{
    (void)evict;
    (void)hop;
    if (!object->resource) {
        ttm_bo_move_null(object, resource);
        return 0;
    }
    return ttm_bo_move_memcpy(object, context, resource);
}

static int memory_reserve(struct ttm_device *device, struct ttm_resource *resource)
{
    if (resource->mem_type == TTM_PL_SYSTEM)
        return 0;
    resource->bus.offset = page_to_phys(test_of(device)->vram) + (resource->start << PAGE_SHIFT);
    resource->bus.is_iomem = true;
    resource->bus.caching = ttm_cached;   // RAM, already mapped write-back by the kernel
    return 0;
}

static const struct ttm_device_funcs test_functions = {
    .ttm_tt_create = table_create, .ttm_tt_destroy = table_destroy, .eviction_valuable = ttm_bo_eviction_valuable,
    .evict_flags = evict_flags, .move = object_move_backend, .io_mem_reserve = memory_reserve,
};

static void object_destroy(struct ttm_buffer_object *object)
{
    dma_resv_fini(&object->base._resv);
    kfree(object);
}

static struct ttm_buffer_object *object_create(struct test_device *test, struct ttm_placement *placement)
{
    struct ttm_operation_ctx context = { 0 };
    struct ttm_buffer_object *object = kzalloc(sizeof(*object), GFP_KERNEL);
    if (!object)
        return NULL;
    object->base.size = TEST_OBJECT_BYTES;
    dma_resv_init(&object->base._resv);
    drm_vma_node_reset(&object->base.vma_node);
    if (ttm_bo_init_reserved(&test->device, object, ttm_bo_type_device, placement, 0, &context, NULL, NULL,
                             object_destroy))
        return NULL;   // ttm_bo_init_reserved dropped the object
    ttm_bo_unreserve(object);
    return object;
}

/* Byte b of the object holds (b + seed) mod 251, a pattern no page shift or zero page reproduces. */
static bool contents_access(struct ttm_buffer_object *object, u8 seed, bool write)
{
    struct iosys_map map;
    bool same = true;
    dma_resv_lock(object->base.resv, NULL);
    if (ttm_bo_vmap(object, &map)) {
        dma_resv_unlock(object->base.resv);
        return false;
    }
    for (size_t offset = 0; offset < TEST_OBJECT_BYTES; offset++) {
        u8 expected = (u8)((offset + seed) % 251);
        if (write)
            iosys_map_wr(&map, offset, u8, expected);
        else
            same = same && iosys_map_rd(&map, offset, u8) == expected;
    }
    ttm_bo_vunmap(object, &map);
    dma_resv_unlock(object->base.resv);
    return same;
}

static bool object_move(struct ttm_buffer_object *object, struct ttm_placement *placement)
{
    struct ttm_operation_ctx context = { 0 };
    dma_resv_lock(object->base.resv, NULL);
    bool moved = !ttm_bo_validate(object, placement, &context) &&
                 object->resource->mem_type == placement->placement[0].mem_type;
    dma_resv_unlock(object->base.resv);
    return moved;
}

/* VRAM to system pages of the given caching and back, keeping every byte. */
static bool round_trip_test(struct test_device *test, enum ttm_caching caching, u8 seed)
{
    test->caching = caching;
    struct ttm_buffer_object *object = object_create(test, &vram_placement);
    if (!object)
        return false;
    bool passed = contents_access(object, seed, true) && object_move(object, &system_placement) &&
                  object->ttm->caching == caching && contents_access(object, seed, false) &&
                  object_move(object, &vram_placement) && contents_access(object, seed, false);
    ttm_bo_put(object);
    return passed;
}

/* Four objects fill the 16 VRAM pages; a fifth evicts one to system memory, which keeps its contents. */
static bool eviction_test(struct test_device *test)
{
    struct ttm_buffer_object *objects[TEST_VRAM_PAGES / TEST_OBJECT_PAGES + 1] = { NULL };
    bool passed = true;
    test->caching = ttm_cached;
    for (size_t index = 0; index < ARRAY_SIZE(objects) && passed; index++) {
        objects[index] = object_create(test, &vram_placement);
        passed = objects[index] && contents_access(objects[index], (u8)index, true);
    }
    size_t evicted = 0;
    for (size_t index = 0; index < ARRAY_SIZE(objects) && passed; index++)
        if (objects[index]->resource->mem_type == TTM_PL_SYSTEM)
            evicted++;
    for (size_t index = 0; index < ARRAY_SIZE(objects) && passed; index++)
        passed = contents_access(objects[index], (u8)index, false);
    for (size_t index = 0; index < ARRAY_SIZE(objects); index++)
        if (objects[index])
            ttm_bo_put(objects[index]);
    return passed && evicted == 1;
}

/* A populated system object goes to shmem backing and comes back on its next mapping. */
static bool swap_test(struct test_device *test)
{
    struct ttm_operation_ctx context = { 0 };
    test->caching = ttm_cached;
    struct ttm_buffer_object *object = object_create(test, &system_placement);
    if (!object)
        return false;
    bool passed = contents_access(object, 7, true) &&
                  ttm_device_swapout(&test->device, &context, GFP_KERNEL) == TEST_OBJECT_PAGES &&
                  ttm_tt_is_swapped(object->ttm) && contents_access(object, 7, false);
    ttm_bo_put(object);
    return passed;
}

static struct test_device *test_device_create(bool use_dma_alloc)
{
    struct test_device *test = kzalloc(sizeof(*test), GFP_KERNEL);
    if (!test)
        return NULL;
    test->vram = alloc_pages(GFP_KERNEL | __GFP_ZERO, TEST_VRAM_ORDER);
    device_initialize(&test->dev);
    test->dev.coherent_dma_mask = DMA_BIT_MASK(64);
    test->dev.dma_mask = &test->dev.coherent_dma_mask;
    test->mapping.i_mmap = RB_ROOT_CACHED;
    drm_vma_offset_manager_init(&test->offsets, TEST_OFFSET_PAGES, TEST_OFFSET_PAGES);
    if (test->vram && !ttm_device_init(&test->device, &test_functions, &test->dev, &test->mapping, &test->offsets,
                                       use_dma_alloc, false)) {
        if (!ttm_range_man_init(&test->device, TTM_PL_VRAM, false, TEST_VRAM_PAGES))
            return test;
        ttm_device_fini(&test->device);
    }
    drm_vma_offset_manager_destroy(&test->offsets);
    if (test->vram)
        __free_pages(test->vram, TEST_VRAM_ORDER);
    kfree(test);
    return NULL;
}

static bool test_device_destroy(struct test_device *test)
{
    bool empty = !ttm_resource_manager_usage(ttm_manager_type(&test->device, TTM_PL_VRAM));
    empty = !ttm_range_man_fini(&test->device, TTM_PL_VRAM) && empty;
    ttm_device_fini(&test->device);
    drm_vma_offset_manager_destroy(&test->offsets);
    __free_pages(test->vram, TEST_VRAM_ORDER);
    kfree(test);
    return empty;
}

bool linux_compatibility_graphics_memory_self_test(void)
{
    struct test_device *pages = test_device_create(false);
    struct test_device *coherent = test_device_create(true);
    bool passed = pages && coherent && round_trip_test(pages, ttm_cached, 1) &&
                  round_trip_test(pages, ttm_write_combined, 2) && round_trip_test(pages, ttm_uncached, 3) &&
                  round_trip_test(coherent, ttm_write_combined, 4) && eviction_test(pages) && swap_test(pages);
    if (pages)
        passed = test_device_destroy(pages) && passed;
    if (coherent)
        passed = test_device_destroy(coherent) && passed;
    return passed;
}
