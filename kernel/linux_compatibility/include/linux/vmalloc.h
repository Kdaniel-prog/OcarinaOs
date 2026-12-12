/* linux/vmalloc.h — large allocations, served as physically contiguous pages for now. */
#pragma once
#include <linux/types.h>
#include <linux/mm.h>

void *vmalloc(unsigned long size);
void *vzalloc(unsigned long size);
void  vfree(const void *address);

#define vmalloc_to_page(address) virt_to_page(address)
#define vmalloc_array(count, size) vmalloc(size_mul(count, size))
#define vcalloc(count, size)       vzalloc(size_mul(count, size))
