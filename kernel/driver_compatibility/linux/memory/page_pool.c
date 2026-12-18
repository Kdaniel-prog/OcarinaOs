/* kernel/driver_compatibility/linux/memory/page_pool.c — page pools on the shim's struct pages, after net/core/page_pool.c (see docs/drivers/linux-driver-compatibility.md, "Pages, vmemmap and page pools"). */
#include <linux/dma-mapping.h>
#include <linux/slab.h>
#include <linux/err.h>
#include <net/page_pool/helpers.h>
#include "driver_compatibility/linux/kernel_bridge.h"

#define DMA_ATTRIBUTES  (DMA_ATTR_SKIP_CPU_SYNC | DMA_ATTR_WEAK_ORDERING)
#define FRAG_BIAS_MAX   (LONG_MAX >> 1)
#define DEFAULT_CACHE   PP_ALLOC_CACHE_SIZE

static size_t pool_page_bytes(const struct page_pool *pool)
{
    return (size_t)PAGE_SIZE << pool->p.order;
}

static u32 pages_in_flight(const struct page_pool *pool)
{
    return pool->pages_state_hold_cnt - (u32)atomic_read(&pool->pages_state_release_cnt);
}

/* The pool is gone from its driver; the last page that comes back frees it (Linux polls with a delayed work instead). */
static void pool_free_when_idle(struct page_pool *pool)
{
    if (pool->destroy_cnt && !pages_in_flight(pool))
        kfree(pool);
}

static void page_dma_sync_for_device(const struct page_pool *pool, struct page *page, u32 size)
{
    if (pool->dma_sync)
        dma_sync_single_range_for_device(pool->p.dev, page_pool_get_dma_addr(page), pool->p.offset,
                                         min(size, pool->p.max_len), pool->p.dma_dir);
}

/* Gives the page back to the allocator; any other holder keeps it alive as an ordinary page. */
static void page_release(struct page_pool *pool, struct page *page)
{
    if (pool->dma_map)
        dma_unmap_page_attrs(pool->p.dev, page_pool_get_dma_addr(page), pool_page_bytes(pool), pool->p.dma_dir,
                             DMA_ATTRIBUTES);
    page->pp_magic = 0;
    page->pp = NULL;
    page->dma_addr = 0;
    atomic_inc(&pool->pages_state_release_cnt);
    put_page(page);
}

struct page_pool *page_pool_create(const struct page_pool_params *params)
{
    bool dma_map = params->flags & PP_FLAG_DMA_MAP;
    bool dma_sync = params->flags & PP_FLAG_DMA_SYNC_DEV;
    if ((dma_map || dma_sync) && !params->dev)
        return ERR_PTR(-EINVAL);
    if (dma_sync && (!dma_map || !params->max_len))
        return ERR_PTR(-EINVAL);
    struct page_pool *pool = kzalloc(sizeof(*pool), GFP_KERNEL);
    if (!pool)
        return ERR_PTR(-ENOMEM);
    pool->p = params->fast;
    pool->slow = params->slow;
    pool->p.pool_size = pool->p.pool_size ? min_t(unsigned int, pool->p.pool_size, PP_ALLOC_CACHE_SIZE) : DEFAULT_CACHE;
    pool->dma_map = dma_map;
    pool->dma_sync = dma_sync;
    pool->dma_sync_for_cpu = dma_map;
    refcount_set(&pool->user_cnt, 1);
    return pool;
}

static struct page *page_allocate_fresh(struct page_pool *pool, gfp_t flags)
{
    struct page *page = alloc_pages(flags | __GFP_COMP, pool->p.order);
    if (!page)
        return NULL;
    if (pool->dma_map) {
        dma_addr_t address = dma_map_page_attrs(pool->p.dev, page, 0, pool_page_bytes(pool), pool->p.dma_dir,
                                                DMA_ATTRIBUTES);
        if (dma_mapping_error(pool->p.dev, address)) {
            put_page(page);
            return NULL;
        }
        page->dma_addr = address;
    }
    page->pp_magic |= PP_SIGNATURE;
    page->pp = pool;
    pool->pages_state_hold_cnt++;
    page_dma_sync_for_device(pool, page, pool->p.max_len);
    return page;
}

netmem_ref page_pool_alloc_netmems(struct page_pool *pool, gfp_t flags)
{
    struct page *page = pool->alloc.count ? netmem_to_page(pool->alloc.cache[--pool->alloc.count])
                                          : page_allocate_fresh(pool, flags);
    if (!page)
        return 0;
    atomic_long_set(&page->pp_ref_count, 1);
    return page_to_netmem(page);
}

struct page *page_pool_alloc_pages(struct page_pool *pool, gfp_t flags)
{
    return netmem_to_page(page_pool_alloc_netmems(pool, flags));
}

/* A page can be reused only while the pool is its sole owner; this call has already dropped the pp reference. */
static bool page_recyclable(const struct page *page)
{
    return page_ref_count(page) == 1 && !page_is_pfmemalloc(page);
}

void page_pool_put_unrefed_netmem(struct page_pool *pool, netmem_ref netmem, unsigned int dma_sync_size, bool allow_direct)
{
    (void)allow_direct;
    struct page *page = netmem_to_page(netmem_compound_head(netmem));
    if (!pool->destroy_cnt && page_recyclable(page) && pool->alloc.count < pool->p.pool_size) {
        page_dma_sync_for_device(pool, page, dma_sync_size);
        pool->alloc.cache[pool->alloc.count++] = page_to_netmem(page);
        return;
    }
    page_release(pool, page);
    pool_free_when_idle(pool);
}

void page_pool_put_unrefed_page(struct page_pool *pool, struct page *page, unsigned int dma_sync_size, bool allow_direct)
{
    page_pool_put_unrefed_netmem(pool, page_to_netmem(page), dma_sync_size, allow_direct);
}

/* The frag page is shared by up to FRAG_BIAS_MAX users; the pool's own share is returned when the page fills. */
static netmem_ref frag_page_drain(struct page_pool *pool, netmem_ref netmem)
{
    if (page_pool_unref_netmem(netmem, FRAG_BIAS_MAX - pool->frag_users))
        return 0;
    if (page_recyclable(netmem_to_page(netmem))) {
        page_pool_fragment_netmem(netmem, 1);
        return netmem;
    }
    page_release(pool, netmem_to_page(netmem));
    return 0;
}

/* The page's first fragment starts at offset 0; the pool holds FRAG_BIAS_MAX references, returned by frag_page_drain. */
static netmem_ref frag_page_start(struct page_pool *pool, netmem_ref netmem, unsigned int *offset, unsigned int size)
{
    pool->frag_page = netmem;
    pool->frag_offset = size;
    pool->frag_users = 1;
    *offset = 0;
    page_pool_fragment_netmem(netmem, FRAG_BIAS_MAX);
    return netmem;
}

netmem_ref page_pool_alloc_frag_netmem(struct page_pool *pool, unsigned int *offset, unsigned int size, gfp_t flags)
{
    netmem_ref netmem = pool->frag_page;
    size = ALIGN(size, dma_get_cache_alignment());
    if (WARN_ON(size > pool_page_bytes(pool)))
        return 0;
    *offset = pool->frag_offset;
    if (netmem && *offset + size > pool_page_bytes(pool)) {
        netmem = frag_page_drain(pool, netmem);
        if (netmem)
            return frag_page_start(pool, netmem, offset, size);
    }
    if (!netmem) {
        netmem = page_pool_alloc_netmems(pool, flags);
        pool->frag_page = 0;
        return netmem ? frag_page_start(pool, netmem, offset, size) : 0;
    }
    pool->frag_users++;
    pool->frag_offset = *offset + size;
    return netmem;
}

struct page *page_pool_alloc_frag(struct page_pool *pool, unsigned int *offset, unsigned int size, gfp_t flags)
{
    return netmem_to_page(page_pool_alloc_frag_netmem(pool, offset, size, flags));
}

void page_pool_destroy(struct page_pool *pool)
{
    if (!refcount_dec_and_test(&pool->user_cnt))
        return;
    netmem_ref netmem = pool->frag_page;
    pool->frag_page = 0;
    if (netmem && !page_pool_unref_netmem(netmem, FRAG_BIAS_MAX - pool->frag_users))
        page_release(pool, netmem_to_page(netmem));
    while (pool->alloc.count)
        page_release(pool, netmem_to_page(pool->alloc.cache[--pool->alloc.count]));
    pool->destroy_cnt = 1;
    pool_free_when_idle(pool);
}

/* ── Boot self-test: allocation, recycling into the cache, a shared page, fragments, destroy with a page in flight ── */

#define SELF_TEST_POOL_SIZE     3
#define SELF_TEST_FRAGMENT      1024

static bool pool_page_is_recycled(struct page_pool *pool, struct page *page)
{
    page_pool_put_full_page(pool, page, false);
    struct page *again = page_pool_alloc_pages(pool, GFP_KERNEL);
    bool recycled = again == page && atomic_long_read(&page->pp_ref_count) == 1;
    page_pool_put_full_page(pool, again, false);
    return recycled;
}

static bool pool_shared_page_leaves(struct page_pool *pool)
{
    struct page *page = page_pool_alloc_pages(pool, GFP_KERNEL);
    if (!page)
        return false;
    get_page(page);   /* another owner, as an skb clone would be */
    page_pool_put_full_page(pool, page, false);
    bool released = !page_pool_page_is_pp(page) && page_ref_count(page) == 1;
    put_page(page);
    return released;
}

static bool pool_cache_is_bounded(struct page_pool *pool)
{
    struct page *pages[SELF_TEST_POOL_SIZE + 1];
    for (int index = 0; index <= SELF_TEST_POOL_SIZE; index++)
        pages[index] = page_pool_alloc_pages(pool, GFP_KERNEL);
    for (int index = 0; index <= SELF_TEST_POOL_SIZE; index++)
        if (!pages[index])
            return false;
    for (int index = 0; index <= SELF_TEST_POOL_SIZE; index++)
        page_pool_put_full_page(pool, pages[index], false);
    return pool->alloc.count == SELF_TEST_POOL_SIZE && pages_in_flight(pool) == SELF_TEST_POOL_SIZE;
}

static bool pool_fragments_share_a_page(struct page_pool *pool)
{
    unsigned int first_offset, second_offset;
    struct page *first = page_pool_alloc_frag(pool, &first_offset, SELF_TEST_FRAGMENT, GFP_KERNEL);
    struct page *second = page_pool_alloc_frag(pool, &second_offset, SELF_TEST_FRAGMENT, GFP_KERNEL);
    if (!first || !second)
        return false;
    bool shared = first == second && first_offset == 0 && second_offset == SELF_TEST_FRAGMENT;
    page_pool_put_full_page(pool, first, false);
    page_pool_put_full_page(pool, second, false);
    return shared;
}

bool linux_compatibility_page_pool_self_test(void)
{
    unsigned long pages_before = linux_compatibility_frame_pages();
    struct device *device = kzalloc(sizeof(*device), GFP_KERNEL);
    if (!device)
        return false;
    struct page_pool_params parameters = {
        .flags = PP_FLAG_DMA_MAP | PP_FLAG_DMA_SYNC_DEV, .pool_size = SELF_TEST_POOL_SIZE, .nid = NUMA_NO_NODE,
        .dev = device, .dma_dir = DMA_FROM_DEVICE, .max_len = PAGE_SIZE,
    };
    struct page_pool *pool = page_pool_create(&parameters);
    if (IS_ERR(pool)) {
        kfree(device);
        return false;
    }
    struct page *page = page_pool_alloc_pages(pool, GFP_KERNEL);
    bool mapped = page && page_pool_page_is_pp(page) && page->pp == pool && page_pool_get_dma_addr(page) == page_to_phys(page);
    bool recycled = mapped && pool_page_is_recycled(pool, page);
    bool shared_left = mapped && pool_shared_page_leaves(pool);
    bool bounded = pool_cache_is_bounded(pool);
    bool fragments = pool_fragments_share_a_page(pool);
    struct page *in_flight = page_pool_alloc_pages(pool, GFP_KERNEL);
    page_pool_destroy(pool);   /* the pool outlives its driver until the last page returns */
    bool still_held = in_flight && linux_compatibility_frame_pages() > pages_before;
    if (in_flight)
        page_pool_put_full_page(in_flight->pp, in_flight, false);
    kfree(device);
    return mapped && recycled && shared_left && bounded && fragments && still_held &&
           linux_compatibility_frame_pages() == pages_before;
}
