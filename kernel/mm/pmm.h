/*
 * pmm.h — OcarinaOs Physical Memory Manager
 */
#pragma once
#include <stdint.h>
#include <stddef.h>

/*
 * Limine protocol header — provides struct limine_memmap_response
 * and struct limine_memmap_entry.
 * Path is relative to kernel/mm/ where this header lives.
 */
#include "../../hal/limine_requests.h"

/* Initialise the bitmap PMM from the Limine memory map */
void   pmm_init(struct limine_memmap_response *memmap);

/* Allocate one 4 KB physical page — returns physical address, or NULL on OOM */
void  *pmm_alloc(void);

/* Free a previously allocated page */
void   pmm_free(void *page);

/* Return the number of currently free physical pages */
size_t pmm_free_pages(void);