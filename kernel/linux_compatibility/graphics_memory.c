/* Linux TTM resource management on the driver shim. Physical memory migration requires a device backend. */
#include <drm/ttm/ttm_bo.h>
#include <drm/ttm/ttm_device.h>
#include <drm/ttm/ttm_placement.h>
#include <drm/ttm/ttm_range_manager.h>
#include <linux/slab.h>
#include "internal.h"

void ttm_sys_man_init(struct ttm_device *device);

/* An empty manager can be dismantled. Never discard a live placement without a successful move. */
int ttm_bo_evict_first(struct ttm_device *device, struct ttm_resource_manager *manager,
                       struct ttm_operation_ctx *context)
{
    (void)context;
    if (manager->bdev != device)
        return -EINVAL;
    return ttm_resource_manager_usage(manager) ? -EBUSY : -ENOENT;
}

int ttm_mem_io_reserve(struct ttm_device *device, struct ttm_resource *resource)
{
    if (resource->bus.addr || resource->bus.offset)
        return 0;
    resource->bus.is_iomem = false;
    if (!device->funcs || !device->funcs->io_mem_reserve)
        return 0;
    return device->funcs->io_mem_reserve(device, resource);
}

void ttm_mem_io_free(struct ttm_device *device, struct ttm_resource *resource)
{
    if (!resource || (!resource->bus.addr && !resource->bus.offset))
        return;
    if (device->funcs && device->funcs->io_mem_free)
        device->funcs->io_mem_free(device, resource);
    resource->bus.addr = NULL;
    resource->bus.offset = 0;
    resource->bus.is_iomem = false;
}

#define TEST_RANGE_PAGES 16
#define TEST_OBJECT_PAGES 4

static bool placement_test(struct ttm_buffer_object *object)
{
    struct ttm_place place = { .mem_type = TTM_PL_VRAM, .fpfn = 4, .lpfn = 12 };
    struct ttm_resource_manager *manager = ttm_manager_type(object->bdev, place.mem_type);
    struct ttm_resource *low = NULL, *high = NULL, *replacement = NULL;
    bool passed = false;
    if (ttm_resource_alloc(object, &place, &low, NULL) || low->start != place.fpfn)
        goto out;
    place.flags = TTM_PL_FLAG_TOPDOWN;
    if (ttm_resource_alloc(object, &place, &high, NULL) || high->start != place.lpfn - TEST_OBJECT_PAGES)
        goto out;
    if (ttm_resource_alloc(object, &place, &replacement, NULL) != -ENOSPC)
        goto out;
    if (ttm_resource_manager_usage(manager) != 2 * object->base.size)
        goto out;
    ttm_resource_free(object, &low);
    passed = !ttm_resource_alloc(object, &place, &replacement, NULL) && replacement->start == place.fpfn;
out:
    ttm_resource_free(object, &replacement);
    ttm_resource_free(object, &high);
    ttm_resource_free(object, &low);
    return passed && !ttm_resource_manager_usage(manager);
}

static bool system_test(struct ttm_buffer_object *object)
{
    struct ttm_resource_manager *system = &object->bdev->sysman;
    struct ttm_place place = { .mem_type = TTM_PL_SYSTEM };
    struct ttm_resource *resource = NULL;
    if (ttm_resource_alloc(object, &place, &resource, NULL))
        return false;
    bool valid = resource->mem_type == TTM_PL_SYSTEM && ttm_resource_manager_usage(system) == object->base.size;
    ttm_resource_free(object, &resource);
    return valid && !ttm_resource_manager_usage(system);
}

bool linux_compatibility_graphics_memory_self_test(void)
{
    struct ttm_device *device = kzalloc(sizeof(*device), GFP_KERNEL);
    if (!device)
        return false;
    spin_lock_init(&device->lru_lock);
    INIT_LIST_HEAD(&device->unevictable);
    ttm_sys_man_init(device);
    struct ttm_buffer_object object = {
        .bdev = device, .base.size = TEST_OBJECT_PAGES * PAGE_SIZE, .page_alignment = TEST_OBJECT_PAGES,
    };
    bool passed = system_test(&object);
    if (!ttm_range_man_init(device, TTM_PL_VRAM, false, TEST_RANGE_PAGES)) {
        passed = passed && placement_test(&object);
        if (ttm_range_man_fini(device, TTM_PL_VRAM))
            passed = false;
    } else {
        passed = false;
    }
    ttm_resource_manager_set_used(&device->sysman, false);
    ttm_resource_manager_cleanup(&device->sysman);
    kfree(device);
    return passed;
}
