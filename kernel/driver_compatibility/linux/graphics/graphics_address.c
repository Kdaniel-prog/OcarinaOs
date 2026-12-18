/* Exercise Linux GEM object ownership and GPU virtual address tracking without programming page tables. */
#include <drm/drm_drv.h>
#include <drm/drm_gem.h>
#include <drm/drm_gpuvm.h>
#include <linux/slab.h>
#include "driver_compatibility/linux/internal.h"

struct address_test {
    struct drm_device device;
    struct drm_gem_object object;
    struct drm_gpuvm space;
    bool object_released;
    bool space_released;
};

static const struct drm_driver test_driver = {
    .driver_features = DRIVER_GEM | DRIVER_GEM_GPUVA,
};

static void release_space(struct drm_gpuvm *space)
{
    struct address_test *test = container_of(space, struct address_test, space);
    test->space_released = true;
}

static void release_object(struct drm_gem_object *object)
{
    struct address_test *test = container_of(object, struct address_test, object);
    drm_gem_private_object_fini(object);
    test->object_released = true;
}

static const struct drm_gpuvm_ops space_operations = { .vm_free = release_space };
static const struct drm_gem_object_funcs object_operations = { .free = release_object };

static bool check_intervals(struct drm_gpuvm *space)
{
    struct drm_gpuva mapping = { .va = { .addr = PAGE_SIZE, .range = 2 * PAGE_SIZE } };
    struct drm_gpuva collision = { .va = { .addr = 2 * PAGE_SIZE, .range = PAGE_SIZE } };
    if (drm_gpuvm_range_valid(space, 0, PAGE_SIZE) ||
        drm_gpuvm_range_valid(space, U64_MAX - PAGE_SIZE + 1, PAGE_SIZE) ||
        drm_gpuva_insert(space, &mapping))
        return false;
    bool passed = drm_gpuva_find(space, PAGE_SIZE, 2 * PAGE_SIZE) == &mapping;
    if (!drm_gpuva_insert(space, &collision)) {
        drm_gpuva_remove(&collision);
        passed = false;
    }
    drm_gpuva_remove(&mapping);
    return passed && drm_gpuvm_interval_empty(space, PAGE_SIZE, 2 * PAGE_SIZE);
}

bool linux_compatibility_graphics_address_self_test(void)
{
    struct address_test *test = kzalloc(sizeof(*test), GFP_KERNEL);
    if (!test)
        return false;
    test->device.driver = &test_driver;
    test->device.driver_features = test_driver.driver_features;
    test->object.funcs = &object_operations;
    drm_gem_private_object_init(&test->device, &test->object, PAGE_SIZE);
    drm_gpuvm_init(&test->space, "address-test", 0, &test->device, &test->object,
                   0, 16 * PAGE_SIZE, 0, PAGE_SIZE, &space_operations);
    struct drm_gpuvm_exec transaction = { .vm = &test->space, .num_fences = 1 };
    bool passed = false;
    if (!drm_gpuvm_exec_lock(&transaction)) {
        passed = dma_resv_is_locked(test->object.resv) && check_intervals(&test->space);
        drm_gpuvm_exec_unlock(&transaction);
    }
    drm_gem_object_put(&test->object);
    passed = passed && !test->object_released;
    drm_gpuvm_put(&test->space);
    passed = passed && test->space_released && test->object_released;
    kfree(test);
    return passed;
}
