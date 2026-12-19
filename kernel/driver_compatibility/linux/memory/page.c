/* kernel/driver_compatibility/linux/memory/page.c — page allocation, struct page lifetime and page fragments (see docs/drivers/linux-driver-compatibility.md, "Pages, vmemmap and page pools"). */
#include <linux/gfp.h>
#include <linux/vmalloc.h>
#include <linux/mm.h>
#include <linux/page_ref.h>
#include <linux/page_frag_cache.h>
#include <linux/skbuff.h>
#include <linux/string.h>
#include <linux/bug.h>
#include "driver_compatibility/linux/kernel_bridge.h"
#include "driver_compatibility/linux/internal.h"

static_assert(sizeof(struct page) == 56, "the kernel bridge sizes the vmemmap backing for 56-byte struct pages");

/* One count more than the fragments a page can hold, so the cache's own share is never the last one. */
#define PAGE_FRAG_BIAS  (PAGE_SIZE + 1)

static struct page *pages_allocate(gfp_t flags, unsigned long page_count)
{
    unsigned long long limit = flags & (__GFP_DMA | __GFP_DMA32) ? DMA_BIT_MASK(32) : ~0ULL;
    void *address = linux_compatibility_frames_allocate(page_count, limit);
    if (!address)
        return NULL;
    if (flags & __GFP_ZERO)
        memset(address, 0, page_count << PAGE_SHIFT);
    struct page *head = virt_to_page(address);
    for (unsigned long index = 0; index < page_count; index++) {
        struct page *page = head + index;
        memset(page, 0, sizeof(*page));
        atomic_set(&page->_mapcount, -1);
        if (index)
            page->compound_head = (unsigned long)head | 1;
    }
    set_page_count(head, 1);
    return head;
}

DEFINE_STATIC_KEY_FALSE(init_on_free);

/* asm/page_64.h calls these with the page in %rdi and only %rax, %rcx and %rdi clobbered, so they are assembly. */
asm(".pushsection .text\n"
    ".globl clear_page_orig, clear_page_rep, clear_page_erms\n"
    "clear_page_orig:\nclear_page_rep:\nclear_page_erms:\n"
    "    movl $" __stringify(PAGE_SIZE / 8) ", %ecx\n"
    "    xorl %eax, %eax\n"
    "    rep stosq\n"
    "    ret\n"
    ".popsection\n");

void copy_page(void *destination, void *source)
{
    memcpy(destination, source, PAGE_SIZE);
}

/* mm/page_alloc.c split_page: a higher-order allocation becomes single pages, each freed by itself. */
void split_page(struct page *page, unsigned int order)
{
    linux_compatibility_frames_split(page_address(page));
    for (unsigned long index = 1; index < (1UL << order); index++) {
        page[index].compound_head = 0;
        set_page_count(page + index, 1);
    }
}

struct page *__alloc_pages_noprof(gfp_t flags, unsigned int order, int preferred_node, nodemask_t *nodes)
{
    (void)preferred_node;
    (void)nodes;
    return pages_allocate(flags, 1UL << order);
}

/* The PMM block header knows the length, so the order is not needed to give the pages back. */
void __free_pages(struct page *page, unsigned int order)
{
    (void)order;
    put_page(page);
}

void __folio_put(struct folio *folio)
{
    linux_compatibility_frames_free(page_address(&folio->page));
}

unsigned long get_free_pages_noprof(gfp_t flags, unsigned int order)
{
    struct page *page = pages_allocate(flags, 1UL << order);
    return page ? (unsigned long)page_address(page) : 0;
}

unsigned long get_zeroed_page_noprof(gfp_t flags)
{
    return get_free_pages_noprof(flags | __GFP_ZERO, 0);
}

void free_pages(unsigned long address, unsigned int order)
{
    if (address)
        __free_pages(virt_to_page((void *)address), order);
}

void *alloc_pages_exact_noprof(size_t size, gfp_t flags)
{
    struct page *page = pages_allocate(flags, PAGE_ALIGN(size) >> PAGE_SHIFT);
    return page ? page_address(page) : NULL;
}

void free_pages_exact(void *address, size_t size)
{
    (void)size;
    if (address)
        put_page(virt_to_page(address));
}

/* ── Page fragments: one page per cache, its count raised once by a bias that each fragment draws from ── */

static struct page *page_frag_cache_page(const struct page_frag_cache *cache)
{
    return virt_to_page((void *)cache->encoded_page);
}

static bool page_frag_cache_refill(struct page_frag_cache *cache, gfp_t flags)
{
    struct page *page = pages_allocate(flags, 1);
    if (!page)
        return false;
    page_ref_add(page, PAGE_FRAG_BIAS - 1);
    cache->encoded_page = (unsigned long)page_address(page);
    cache->pagecnt_bias = PAGE_FRAG_BIAS;
    cache->offset = 0;
    return true;
}

void *__page_frag_alloc_align(struct page_frag_cache *cache, unsigned int fragment_size, gfp_t flags,
                              unsigned int align_mask)
{
    if (fragment_size > PAGE_SIZE)
        return NULL;
    if (!cache->encoded_page && !page_frag_cache_refill(cache, flags))
        return NULL;
    unsigned int offset = __ALIGN_KERNEL_MASK(cache->offset, ~align_mask);
    if (offset + fragment_size > PAGE_SIZE) {
        struct page *page = page_frag_cache_page(cache);
        if (page_ref_sub_and_test(page, cache->pagecnt_bias)) {   /* no fragment is live: start over in the same page */
            set_page_count(page, PAGE_FRAG_BIAS);
            cache->pagecnt_bias = PAGE_FRAG_BIAS;
        } else {   /* live fragments keep the old page; the last put_page frees it */
            cache->encoded_page = 0;
            if (!page_frag_cache_refill(cache, flags))
                return NULL;
        }
        offset = 0;
    }
    cache->pagecnt_bias--;
    cache->offset = offset + fragment_size;
    return (void *)(cache->encoded_page + offset);
}

void __page_frag_cache_drain(struct page *page, unsigned int count)
{
    if (page_ref_sub_and_test(page, count))
        __folio_put((struct folio *)page);
}

void page_frag_cache_drain(struct page_frag_cache *cache)
{
    if (!cache->encoded_page)
        return;
    __page_frag_cache_drain(page_frag_cache_page(cache), cache->pagecnt_bias);
    cache->encoded_page = 0;
}

void page_frag_free(void *address)
{
    put_page(virt_to_head_page(address));
}

/* ── Boot self-test: lazy vmemmap backing, fragment refcounts, sk_buff heads, then the page pool ── */

#define SELF_TEST_BLOCK_PAGES   64   /* 3584 bytes of struct page: one vmemmap page, two when it straddles a boundary */

static bool vmemmap_self_test(void)
{
    unsigned long backing_before = linux_compatibility_vmemmap_backing_pages();
    struct page *block = pages_allocate(GFP_KERNEL, SELF_TEST_BLOCK_PAGES);
    if (!block)
        return false;
    struct page *last = block + SELF_TEST_BLOCK_PAGES - 1;
    bool lazy = linux_compatibility_vmemmap_backing_pages() - backing_before <= 2;
    bool linked = page_ref_count(block) == 1 && compound_head(last) == block && !page_ref_count(last);
    put_page(last);   /* a tail page acts on the head */
    unsigned long backing_after_free = linux_compatibility_vmemmap_backing_pages();
    struct page *again = pages_allocate(GFP_KERNEL, SELF_TEST_BLOCK_PAGES);
    bool reused = again && linux_compatibility_vmemmap_backing_pages() - backing_after_free <= 2;
    if (again)
        put_page(again);
    return lazy && linked && reused;
}

static bool fragment_self_test(void)
{
    struct page_frag_cache cache;
    page_frag_cache_init(&cache);
    void *first = page_frag_alloc(&cache, 100, GFP_KERNEL);
    void *second = page_frag_alloc(&cache, 100, GFP_KERNEL);
    if (!first || !second)
        return false;
    struct page *page = virt_to_head_page(first);
    bool shared = virt_to_head_page(second) == page && second - first == 100 && page_ref_count(page) == (int)PAGE_FRAG_BIAS;
    page_frag_free(first);
    page_frag_free(second);
    bool balanced = page_ref_count(page) == (int)PAGE_FRAG_BIAS - 2;
    page_frag_cache_drain(&cache);   /* the cache's remaining share was the last count: the page is gone */
    return shared && balanced;
}

static bool skb_head_self_test(void)
{
    struct page_frag_cache cache;
    page_frag_cache_init(&cache);
    unsigned int size = SKB_DATA_ALIGN(1024) + SKB_DATA_ALIGN(sizeof(struct skb_shared_info));
    void *data = page_frag_alloc(&cache, size, GFP_KERNEL);
    struct sk_buff *skb = data ? napi_build_skb(data, size) : NULL;
    if (!skb)
        return false;
    struct page *page = virt_to_head_page(data);
    bool built = skb->head_frag && skb->head == data && skb_tailroom(skb) == SKB_DATA_ALIGN(1024);
    kfree_skb(skb);   /* the head's page fragment goes back */
    bool released = page_ref_count(page) == (int)PAGE_FRAG_BIAS - 1;
    page_frag_cache_drain(&cache);
    return built && released;
}

static bool scattered_mapping_test(void)
{
    struct page *first = alloc_page(GFP_KERNEL);
    struct page *second = alloc_page(GFP_KERNEL);
    struct page *pages[] = { second, first, second };
    unsigned char *view = vmap(pages, ARRAY_SIZE(pages), VM_MAP, PAGE_KERNEL);
    bool passed = false;
    if (view) {
        view[PAGE_SIZE - 1] = 0x31;
        view[PAGE_SIZE] = 0x72;
        passed = is_vmalloc_addr(view) && vmalloc_to_page(view + PAGE_SIZE + 1) == first &&
                 view[3 * PAGE_SIZE - 1] == 0x31 && *(unsigned char *)page_address(first) == 0x72;
        vunmap(view);
        passed = passed && !is_vmalloc_addr(view);
    }
    if (first)
        __free_page(first);
    if (second)
        __free_page(second);
    return passed;
}

bool linux_compatibility_page_self_test(void)
{
    unsigned long pages_before = linux_compatibility_frame_pages();
    bool passed = scattered_mapping_test() && vmemmap_self_test() && fragment_self_test() && skb_head_self_test() &&
                  linux_compatibility_page_pool_self_test();
    return passed && linux_compatibility_frame_pages() == pages_before;
}
