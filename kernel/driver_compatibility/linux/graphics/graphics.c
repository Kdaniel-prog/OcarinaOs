/* Shared Linux DRM memory allocators and asynchronous DMA completion in the driver kernel. */
#include <drm/drm_buddy.h>
#include <drm/drm_mm.h>
#include <drm/drm_print.h>
#include <drm/gpu_scheduler.h>
#include <linux/completion.h>
#include <linux/dma-fence.h>
#include <linux/dma-resv.h>
#include <linux/irq_work.h>
#include <linux/slab.h>
#include "driver_compatibility/linux/internal.h"

void drm_printf(struct drm_printer *printer, const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    drm_vprintf(printer, format, &arguments);
    va_end(arguments);
}

void drm_dev_printk(const struct device *device, const char *level, const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    struct va_format message = { .fmt = format, .va = &arguments };
    dev_printk(level, device, "%pV", &message);
    va_end(arguments);
}

void __drm_err(const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    struct va_format message = { .fmt = format, .va = &arguments };
    printk(KERN_ERR "[drm] %pV", &message);
    va_end(arguments);
}

static bool range_test(void)
{
    struct drm_mm memory;
    struct drm_mm_node node = {0};
    drm_mm_init(&memory, PAGE_SIZE, 16 * PAGE_SIZE);
    bool inserted = !drm_mm_insert_node_generic(&memory, &node, 3 * PAGE_SIZE, 4 * PAGE_SIZE, 0, DRM_MM_INSERT_LOW);
    bool valid = inserted && node.start == 4 * PAGE_SIZE;
    if (inserted)
        drm_mm_remove_node(&node);
    drm_mm_takedown(&memory);
    return valid;
}

static bool buddy_test(void)
{
    struct drm_buddy memory;
    LIST_HEAD(blocks);
    u64 size = 16 * PAGE_SIZE;
    if (drm_buddy_init(&memory, size, PAGE_SIZE))
        return false;
    bool valid = !drm_buddy_alloc_blocks(&memory, 0, size, 3 * PAGE_SIZE, PAGE_SIZE, &blocks, 0);
    valid = valid && memory.avail == size - 3 * PAGE_SIZE;
    drm_buddy_free_list(&memory, &blocks, 0);
    valid = valid && memory.avail == size;
    drm_buddy_fini(&memory);
    return valid;
}

struct completion_test {
    struct dma_fence fence;
    struct irq_work work;
    spinlock_t lock;
};

static const char *test_name(struct dma_fence *fence)
{
    (void)fence;
    return "ocarina-drm-test";
}

static const struct dma_fence_ops test_operations = {
    .get_driver_name = test_name,
    .get_timeline_name = test_name,
};

static void signal_completion(struct irq_work *work)
{
    struct completion_test *test = container_of(work, struct completion_test, work);
    dma_fence_signal(&test->fence);
    dma_fence_put(&test->fence);
}

static bool completion_test_run(void)
{
    struct completion_test *test = kzalloc(sizeof(*test), GFP_KERNEL);
    if (!test)
        return false;
    spin_lock_init(&test->lock);
    dma_fence_init(&test->fence, &test_operations, &test->lock, dma_fence_context_alloc(1), 1);
    init_irq_work(&test->work, signal_completion);
    struct dma_resv reservation;
    dma_resv_init(&reservation);
    bool passed = false;
    if (!dma_resv_lock(&reservation, NULL)) {
        if (!dma_resv_reserve_fences(&reservation, 1)) {
            dma_resv_add_fence(&reservation, &test->fence, DMA_RESV_USAGE_WRITE);
            passed = true;
        }
        dma_resv_unlock(&reservation);
    }
    dma_fence_get(&test->fence);
    irq_work_queue(&test->work);
    passed = passed && dma_resv_wait_timeout(&reservation, DMA_RESV_USAGE_WRITE, false, HZ) > 0;
    dma_resv_fini(&reservation);
    dma_fence_put(&test->fence);
    return passed;
}

/* Submit a CPU completion through the upstream scheduler without touching physical GPU registers. */
struct scheduler_test {
    struct drm_gpu_scheduler scheduler;
    struct drm_sched_entity entity;
    struct drm_sched_job job;
    struct completion released;
    bool ran;
};

static struct dma_fence *run_test_job(struct drm_sched_job *job)
{
    struct scheduler_test *test = container_of(job, struct scheduler_test, job);
    test->ran = true;
    return NULL;
}

static void release_test_job(struct drm_sched_job *job)
{
    struct scheduler_test *test = container_of(job, struct scheduler_test, job);
    drm_sched_job_cleanup(job);
    complete(&test->released);
}

static const struct drm_sched_backend_ops scheduler_operations = {
    .run_job = run_test_job,
    .free_job = release_test_job,
};

static bool scheduler_test_run(void)
{
    const struct drm_sched_init_args args = {
        .ops = &scheduler_operations, .credit_limit = 1, .num_rqs = 1,
        .timeout = MAX_SCHEDULE_TIMEOUT, .name = "drm-test",
    };
    struct scheduler_test *test = kzalloc(sizeof(*test), GFP_KERNEL);
    if (!test)
        return false;
    bool passed = false;
    struct drm_gpu_scheduler *scheduler = &test->scheduler;
    init_completion(&test->released);
    if (drm_sched_init(scheduler, &args))
        goto out;
    if (drm_sched_entity_init(&test->entity, DRM_SCHED_PRIORITY_KERNEL, &scheduler, 1, NULL))
        goto finish;
    if (!drm_sched_job_init(&test->job, &test->entity, 1, NULL, 0)) {
        drm_sched_job_arm(&test->job);
        drm_sched_entity_push_job(&test->job);
        if (!wait_for_completion_timeout(&test->released, HZ))
            return false; /* A late worker still owns the job and its scheduler. */
        passed = test->ran;
    }
    drm_sched_entity_destroy(&test->entity);
finish:
    drm_sched_fini(scheduler);
out:
    kfree(test);
    return passed;
}

bool linux_compatibility_graphics_self_test(void)
{
    return range_test() && buddy_test() && completion_test_run() && scheduler_test_run();
}
