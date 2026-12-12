/* linux/mm_types.h — struct page: a page-frame handle whose address encodes the page frame number. */
#pragma once
#include <linux/types.h>

struct page {
    unsigned long flags;
};

/* see docs/drivers/linux-driver-compatibility.md, "struct page" */
#define linux_compatibility_page_map ((struct page *)0xffffea0000000000UL)
