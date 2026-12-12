/* asm/page.h — 4 KB pages and the direct map between kernel virtual and physical addresses. */
#pragma once
#include <linux/types.h>
#include <linux/const.h>

#define PAGE_SHIFT       12
#define PAGE_SIZE        (_AC(1, UL) << PAGE_SHIFT)
#define PAGE_MASK        (~(PAGE_SIZE - 1))
#define PAGE_ALIGN(address)   (((address) + PAGE_SIZE - 1) & PAGE_MASK)
#define PAGE_ALIGNED(address) (((unsigned long)(address) & (PAGE_SIZE - 1)) == 0)
#define offset_in_page(pointer) ((unsigned long)(pointer) & ~PAGE_MASK)

uint64_t linux_compatibility_virtual_to_physical(const void *address);
void    *linux_compatibility_physical_to_virtual(uint64_t physical_address);

static inline phys_addr_t virt_to_phys(volatile void *address)
{
    return linux_compatibility_virtual_to_physical((const void *)address);
}

static inline void *phys_to_virt(phys_addr_t address)
{
    return linux_compatibility_physical_to_virtual(address);
}

#define __pa(address) virt_to_phys((void *)(address))
#define __va(address) phys_to_virt((phys_addr_t)(address))
