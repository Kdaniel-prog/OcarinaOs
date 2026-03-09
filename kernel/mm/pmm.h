#pragma once
#include <stdint.h>
#include <stddef.h>
#include "../../hal/limine.h"

void pmm_init(struct limine_memmap_response *memmap);
void *pmm_alloc(void);       // 1 fizikai oldal (4KB) foglalása
void  pmm_free(void *page);  // oldal felszabadítása
size_t pmm_free_pages(void); // szabad oldalak száma
