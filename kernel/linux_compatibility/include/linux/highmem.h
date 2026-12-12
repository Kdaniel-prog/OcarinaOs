/* linux/highmem.h — x86_64 has no high memory: every page is in the direct map. */
#pragma once
#include <linux/mm.h>
#include <linux/string.h>

#define kmap(page)                  page_address(page)
#define kunmap(page)                do { (void)(page); } while (0)
#define kmap_local_page(page)       page_address(page)
#define kunmap_local(address)       do { (void)(address); } while (0)
#define kmap_atomic(page)           page_address(page)
#define kunmap_atomic(address)      do { (void)(address); } while (0)

static inline void clear_highpage(struct page *page)
{
    memset(page_address(page), 0, PAGE_SIZE);
}
