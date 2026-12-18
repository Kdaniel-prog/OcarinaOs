/* kernel/compatibility/linux/memory/reclaim/memory_reclaim.h — reclaim scanning over Linux address spaces (see docs/kernel/memory.md, "Reclaim"). */
#pragma once
#include <stdint.h>

/* Registers the scanner with kernel/mm/reclaim/reclaim.c. */
void linux_memory_reclaim_initialize(void);
/* swapoff: swaps every page of the area back in, process by process; 0 or -ENOMEM. */
int  linux_swap_in_area(uint32_t area);
