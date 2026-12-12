/* linux/mm.h — page frame helpers over the OcarinaOs physical memory manager. */
#pragma once
#include <linux/types.h>
#include <linux/kernel.h>
#include <linux/mm_types.h>
#include <linux/gfp.h>
#include <asm/page.h>

#define pfn_to_page(pfn)    (linux_compatibility_page_map + (pfn))
#define page_to_pfn(page)   ((unsigned long)((page) - linux_compatibility_page_map))
#define page_to_phys(page)  ((phys_addr_t)page_to_pfn(page) << PAGE_SHIFT)
#define phys_to_page(physical_address) pfn_to_page((physical_address) >> PAGE_SHIFT)
#define virt_to_page(address)          phys_to_page(virt_to_phys((void *)(address)))
#define page_address(page)             phys_to_virt(page_to_phys(page))
#define page_to_virt(page)             page_address(page)
#define lowmem_page_address(page)      page_address(page)
#define virt_addr_valid(address)       ((unsigned long)(address) >= 0xffff800000000000UL)

static inline int get_order(unsigned long size)
{
    return size <= PAGE_SIZE ? 0 : ilog2((size - 1) >> PAGE_SHIFT) + 1;
}

static inline bool is_vmalloc_addr(const void *address)
{
    (void)address;
    return false;
}
