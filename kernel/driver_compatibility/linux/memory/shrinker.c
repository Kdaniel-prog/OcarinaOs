/* kernel/driver_compatibility/linux/memory/shrinker.c — Linux shrinkers (TTM's page pools) give pages back when OcarinaOs reclaims memory. */
#include <linux/shrinker.h>
#include <linux/slab.h>
#include <linux/list.h>
#include <linux/minmax.h>
#include "driver_compatibility/linux/kernel_bridge.h"
#include "driver_compatibility/linux/internal.h"

static LIST_HEAD(registered_shrinkers);

struct shrinker *shrinker_alloc(unsigned int flags, const char *format, ...)
{
    (void)format;
    struct shrinker *shrinker = kzalloc(sizeof(*shrinker), GFP_KERNEL);
    if (!shrinker)
        return NULL;
    shrinker->flags = flags & ~SHRINKER_REGISTERED;
    shrinker->seeks = DEFAULT_SEEKS;
    INIT_LIST_HEAD(&shrinker->list);
    return shrinker;
}

void shrinker_register(struct shrinker *shrinker)
{
    list_add_tail(&shrinker->list, &registered_shrinkers);
    shrinker->flags |= SHRINKER_REGISTERED;
}

void shrinker_free(struct shrinker *shrinker)
{
    if (!shrinker)
        return;
    if (shrinker->flags & SHRINKER_REGISTERED)
        list_del(&shrinker->list);
    kfree(shrinker);
}

/* mm/shrinker.c do_shrink_slab, one pass: each shrinker scans what it counts until target objects are freed. */
static unsigned long shrinker_run(struct shrinker *shrinker, unsigned long target)
{
    struct shrink_control control = { .gfp_mask = GFP_KERNEL, .nr_to_scan = target };
    unsigned long count = shrinker->count_objects(shrinker, &control);
    if (!count || count == SHRINK_EMPTY)
        return 0;
    control.nr_to_scan = min(count, target);
    unsigned long freed = shrinker->scan_objects(shrinker, &control);
    return freed == SHRINK_STOP ? 0 : freed;
}

/* Called by system reclaim, which must not wait for Linux code that may itself wait for memory: a busy Linux lock skips the pass. */
unsigned long linux_compatibility_shrink(unsigned long target)
{
    struct task_struct *task = linux_compatibility_call_try_enter();
    if (!task)
        return 0;
    unsigned long freed = 0;
    struct shrinker *shrinker;
    list_for_each_entry(shrinker, &registered_shrinkers, list) {
        if (freed >= target)
            break;
        freed += shrinker_run(shrinker, target - freed);
    }
    linux_compatibility_call_leave(task);
    return freed;
}
