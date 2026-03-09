#pragma once
#include <stdint.h>
#include <stddef.h>

// x86_64 lap tábla bejegyzés flagek
#define VMM_PRESENT   (1ULL << 0)
#define VMM_WRITABLE  (1ULL << 1)
#define VMM_USER      (1ULL << 2)
#define VMM_NX        (1ULL << 63)

// Kernel és user virtuális cím tartományok
#define KERNEL_BASE   0xFFFFFFFF80000000ULL
#define HHDM_BASE     0xFFFF800000000000ULL  // Higher Half Direct Map kezdete

typedef uint64_t pagemap_t;  // PML4 fizikai cím

// VMM inicializálás – HHDM offset beállítása
void vmm_init(uint64_t hhdm_offset);

// Fizikai cím → HHDM virtuális cím (kernel belső használatra)
void *phys_to_virt(uint64_t phys);
uint64_t virt_to_phys(void *virt);

// Új lapozási tér létrehozása (process-enkénti)
pagemap_t *vmm_new_pagemap(void);

// Lap leképezés: virt → phys a megadott pagemap-ben
void vmm_map_page(pagemap_t *pml4, uint64_t virt, uint64_t phys, uint64_t flags);

// Lap törlése
void vmm_unmap_page(pagemap_t *pml4, uint64_t virt);

// Pagemap aktiválása (CR3 betöltés)
void vmm_switch_pagemap(pagemap_t *pml4);

// A kernel alap pagemap-je
extern pagemap_t *kernel_pagemap;
