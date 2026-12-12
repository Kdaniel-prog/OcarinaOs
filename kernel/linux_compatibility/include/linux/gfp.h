/* linux/gfp.h — page allocation. */
#pragma once
#include <linux/types.h>
#include <linux/gfp_types.h>
#include <linux/mm_types.h>

struct page  *alloc_pages(gfp_t flags, unsigned int order);
void          __free_pages(struct page *page, unsigned int order);
unsigned long __get_free_pages(gfp_t flags, unsigned int order);
unsigned long get_zeroed_page(gfp_t flags);
void          free_pages(unsigned long address, unsigned int order);
void         *alloc_pages_exact(size_t size, gfp_t flags);
void          free_pages_exact(void *address, size_t size);

#define alloc_page(flags)         alloc_pages(flags, 0)
#define __free_page(page)         __free_pages(page, 0)
#define __get_free_page(flags)    __get_free_pages(flags, 0)
#define free_page(address)        free_pages(address, 0)
#define gfpflags_allow_blocking(flags) (((flags) & __GFP_DIRECT_RECLAIM) != 0)
