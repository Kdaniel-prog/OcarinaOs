/* kernel/linux/memory_reclaim.h — reclaim scanning over Linux address spaces (see docs/memory.md, "Reclaim"). */
#pragma once

/* Registers the scanner with kernel/mm/reclaim.c. */
void linux_memory_reclaim_initialize(void);
