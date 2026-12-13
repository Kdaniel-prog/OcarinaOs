#include "vmm.h"
#include "pmm.h"
#include "../lib/memory.h"
#include "platform/serial.h"
#include "platform/limine_requests.h"
#include "cpu/tlb.h"
#include <stddef.h>
#include <stdint.h>

static uint64_t hhdm_off = 0;
pagemap_t *kernel_pagemap = NULL;

// ── Helpers ───────────────────────────────────────────────────────────────────

void *phys_to_virt(uint64_t phys) {
    return (void *)(phys + hhdm_off);
}

uint64_t virt_to_phys(void *virt) {
    return (uint64_t)virt - hhdm_off;
}

// Allocate a zeroed physical page, return its HHDM virtual pointer
static uint64_t *alloc_table(void) {
    uint64_t phys = (uint64_t)pmm_alloc();
    if (!phys) {
        serial_puts("[VMM] FATAL: OOM allocating page table!\n");
        for (;;) __asm__ volatile ("hlt");
    }
    uint64_t *tbl = phys_to_virt(phys);
    for (int i = 0; i < 512; i++) tbl[i] = 0;
    return tbl;
}

// ── Page table index extraction ───────────────────────────────────────────────

static inline uint64_t pml4_idx(uint64_t virt) { return (virt >> 39) & 0x1FF; }
static inline uint64_t pdpt_idx(uint64_t virt)  { return (virt >> 30) & 0x1FF; }
static inline uint64_t pd_idx(uint64_t virt)    { return (virt >> 21) & 0x1FF; }
static inline uint64_t pt_idx(uint64_t virt)    { return (virt >> 12) & 0x1FF; }

// ── Get or create next-level page table ───────────────────────────────────────

static uint64_t *get_or_create(uint64_t *table, uint64_t idx, uint64_t flags) {
    if (table[idx] & VMM_PRESENT) {
        return phys_to_virt(table[idx] & VMM_ADDRESS_MASK);
    }
    uint64_t *child = alloc_table();
    table[idx] = virt_to_phys(child) | VMM_PRESENT | flags;
    return child;
}

/* Only user-half tables carry the user bit, so no higher-half entry is ever reachable from ring 3. */
static uint64_t table_flags_for(uint64_t virt) {
    return virt < VMM_USER_HALF_END ? VMM_WRITABLE | VMM_USER : VMM_WRITABLE;
}

// ── Public API ────────────────────────────────────────────────────────────────

void vmm_map_page(pagemap_t *pml4_phys, uint64_t virt, uint64_t phys, uint64_t flags) {
    uint64_t *pml4 = phys_to_virt((uint64_t)pml4_phys);
    uint64_t *pdpt = get_or_create(pml4, pml4_idx(virt), table_flags_for(virt));
    uint64_t *pd   = get_or_create(pdpt, pdpt_idx(virt), table_flags_for(virt));
    uint64_t *pt   = get_or_create(pd,   pd_idx(virt),   table_flags_for(virt));
    pt[pt_idx(virt)] = (phys & VMM_ADDRESS_MASK) | VMM_PRESENT | flags;
}

uint64_t *vmm_get_pte(pagemap_t *pml4_phys, uint64_t virt, int create) {
    uint64_t *table = phys_to_virt((uint64_t)pml4_phys);
    uint64_t indices[3] = { pml4_idx(virt), pdpt_idx(virt), pd_idx(virt) };
    for (int level = 0; level < 3; level++) {
        uint64_t entry = table[indices[level]];
        if (!(entry & VMM_PRESENT)) {
            if (!create) return NULL;
            table = get_or_create(table, indices[level], table_flags_for(virt));
        } else {
            table = phys_to_virt(entry & VMM_ADDRESS_MASK);
        }
    }
    return &table[pt_idx(virt)];
}

void vmm_unmap_page(pagemap_t *pml4_phys, uint64_t virt) {
    uint64_t *pml4 = phys_to_virt((uint64_t)pml4_phys);
    if (!(pml4[pml4_idx(virt)] & VMM_PRESENT)) return;
    uint64_t *pdpt = phys_to_virt(pml4[pml4_idx(virt)] & VMM_ADDRESS_MASK);
    if (!(pdpt[pdpt_idx(virt)] & VMM_PRESENT)) return;
    uint64_t *pd   = phys_to_virt(pdpt[pdpt_idx(virt)] & VMM_ADDRESS_MASK);
    if (!(pd[pd_idx(virt)] & VMM_PRESENT)) return;
    uint64_t *pt   = phys_to_virt(pd[pd_idx(virt)] & VMM_ADDRESS_MASK);
    pt[pt_idx(virt)] = 0;
    // Invalidate TLB entry
    __asm__ volatile ("invlpg (%0)" :: "r"(virt) : "memory");
}

pagemap_t *vmm_new_pagemap(void) {
    uint64_t *pml4 = alloc_table();

    // Copy kernel higher-half entries from kernel pagemap
    if (kernel_pagemap) {
        uint64_t *kpml4 = phys_to_virt((uint64_t)kernel_pagemap);
        for (int i = 256; i < 512; i++) {
            pml4[i] = kpml4[i];
        }
    }
    return (pagemap_t *)virt_to_phys(pml4);
}

void vmm_switch_pagemap(pagemap_t *pml4_phys) {
    __asm__ volatile ("mov %0, %%cr3" :: "r"((uint64_t)pml4_phys) : "memory");
}

// ── User page maps of new images and their teardown ──────────────────────────

int vmm_map_zeroed_pages(pagemap_t *pagemap, const vmm_page_range_t *range) {
    for (uint64_t index = 0; index < range->page_count; index++) {
        uint64_t *entry = vmm_get_pte(pagemap, range->start + index * VMM_PAGE_SIZE, 1);
        if (*entry & VMM_PRESENT) continue;
        void *page = pmm_allocate_page(range->tag);
        if (!page) return -1;
        memset(phys_to_virt((uint64_t)page), 0, VMM_PAGE_SIZE);
        *entry = (uint64_t)page | VMM_PRESENT | VMM_OWNED_PAGE | range->flags;
    }
    return 0;
}

int vmm_copy_to_pagemap(pagemap_t *pagemap, uint64_t address, const void *source, uint64_t length) {
    const uint8_t *bytes = source;
    while (length) {
        uint64_t *entry = vmm_get_pte(pagemap, address, 0);
        if (!entry || !(*entry & VMM_PRESENT)) return -1;
        uint64_t offset = address & (VMM_PAGE_SIZE - 1);
        uint64_t chunk = VMM_PAGE_SIZE - offset < length ? VMM_PAGE_SIZE - offset : length;
        uint8_t *destination = (uint8_t *)phys_to_virt(*entry & VMM_ADDRESS_MASK) + offset;
        for (uint64_t byte = 0; byte < chunk; byte++) destination[byte] = bytes[byte];
        bytes += chunk;
        address += chunk;
        length -= chunk;
    }
    return 0;
}

/* Level 4 is the PML4 (user half only), level 1 a page table whose owned pages go too. */
static void release_user_table(uint64_t table_physical, int level) {
    uint64_t *table = phys_to_virt(table_physical);
    int entry_count = level == 4 ? VMM_HIGHER_HALF_FIRST_ENTRY : VMM_ENTRIES_PER_TABLE;
    for (int index = 0; index < entry_count; index++) {
        uint64_t entry = table[index];
        if (!(entry & VMM_PRESENT)) continue;
        if (level > 1) release_user_table(entry & VMM_ADDRESS_MASK, level - 1);
        else if (entry & VMM_OWNED_PAGE) pmm_free((void *)(entry & VMM_ADDRESS_MASK));
    }
    pmm_free((void *)table_physical);
}

void vmm_release_user_pagemap(pagemap_t *pagemap) {
    release_user_table((uint64_t)pagemap, 4);
}

// ── MMIO mapping ─────────────────────────────────────────────────────────────
//
// Device MMIO BARs live at arbitrary high physical addresses that are NOT
// covered by the Higher Half Direct Map (HHDM).  We maintain a simple bump
// allocator inside the 1 GB window [MMIO_VIRT_BASE, MMIO_VIRT_END) that sits
// just below the kernel at -2 GB.
//
// Every mapping is installed in kernel_pagemap so it is automatically
// inherited by all user processes (higher-half PML4 entries are shared by
// vmm_new_pagemap).  No TLB shootdown is needed here because MMIO regions
// are only mapped once during early init, before any other CPU is online.

static uint64_t mmio_virt_bump = MMIO_VIRT_BASE;

uint64_t vmm_map_mmio(uint64_t phys, uint64_t size) {
    // Align base down and size up to 4 KB boundaries.
    uint64_t phys_base  = phys & ~(VMM_PAGE_SIZE - 1);
    uint64_t page_offset = phys - phys_base;          // offset within first page
    uint64_t map_size   = (page_offset + size + VMM_PAGE_SIZE - 1) & ~(VMM_PAGE_SIZE - 1);

    if (mmio_virt_bump + map_size > MMIO_VIRT_END) {
        serial_puts("[VMM] FATAL: MMIO virtual window exhausted!\n");
        for (;;) __asm__ volatile ("hlt");
    }

    uint64_t virt_base = mmio_virt_bump;
    mmio_virt_bump += map_size;

    // Kernel-only, never executable, uncacheable (PCD+PWT = PAT entry 3, UC in Limine's PAT layout).
    for (uint64_t off = 0; off < map_size; off += VMM_PAGE_SIZE) {
        vmm_map_page(kernel_pagemap,
                     virt_base  + off,
                     phys_base  + off,
                     VMM_PRESENT | VMM_WRITABLE | VMM_NX | VMM_WRITE_THROUGH | VMM_CACHE_DISABLE);
    }

    serial_puts("[VMM] MMIO mapped phys=0x");
    // Inline hex print (no libc available)
    {
        char buf[17]; buf[16] = '\0';
        uint64_t v = phys_base;
        for (int i = 15; i >= 0; i--) {
            int n = (int)(v & 0xF);
            buf[i] = n < 10 ? '0' + n : 'a' + n - 10;
            v >>= 4;
        }
        char *p = buf;
        while (*p == '0' && *(p+1) != '\0') p++;
        serial_puts(p);
    }
    serial_puts(" -> virt=0x");
    {
        char buf[17]; buf[16] = '\0';
        uint64_t v = virt_base;
        for (int i = 15; i >= 0; i--) {
            int n = (int)(v & 0xF);
            buf[i] = n < 10 ? '0' + n : 'a' + n - 10;
            v >>= 4;
        }
        char *p = buf;
        while (*p == '0' && *(p+1) != '\0') p++;
        serial_puts(p);
    }
    serial_puts("\n");

    // Return the virtual address of the *exact* byte the caller requested
    // (preserving the sub-page offset so BAR registers line up correctly).
    return virt_base + page_offset;
}

// ── Init ─────────────────────────────────────────────────────────────────────

static void serial_hex(uint64_t val) {
    char buf[17]; buf[16] = '\0';
    for (int i = 15; i >= 0; i--) {
        int n = val & 0xF;
        buf[i] = n < 10 ? '0' + n : 'a' + n - 10;
        val >>= 4;
    }
    char *p = buf;
    while (*p == '0' && *(p+1) != '\0') p++;
    serial_puts("0x"); serial_puts(p);
}

/* Limine marks its higher-half tables user-accessible; the kernel half must not be. */
static void clear_user_bits(uint64_t *table, int level) {
    for (uint64_t index = 0; index < VMM_ENTRIES_PER_TABLE; index++) {
        if (!(table[index] & VMM_PRESENT)) continue;
        table[index] &= ~VMM_USER;
        if (level < 3 && !(level > 0 && (table[index] & VMM_HUGE)))
            clear_user_bits(phys_to_virt(table[index] & VMM_ADDRESS_MASK), level + 1);
    }
}

void vmm_init(uint64_t hhdm_offset) {
    hhdm_off = hhdm_offset;
    serial_puts("[VMM] HHDM offset: ");
    serial_hex(hhdm_offset);
    serial_puts("\n");

    uint64_t cr3;
    __asm__ volatile ("mov %%cr3, %0" : "=r"(cr3));
    uint64_t *limine_pml4 = phys_to_virt(cr3 & VMM_ADDRESS_MASK);

    // Kernel PML4: only the higher half (no lower-half identity map); everything except the kernel image is never executed.
    uint64_t *pml4 = alloc_table();
    for (uint64_t index = VMM_HIGHER_HALF_FIRST_ENTRY; index < VMM_ENTRIES_PER_TABLE; index++) {
        pml4[index] = limine_pml4[index] & ~VMM_USER;
        if (!(pml4[index] & VMM_PRESENT)) continue;
        if (index != pml4_idx(KERNEL_BASE)) pml4[index] |= VMM_NX;
        clear_user_bits(phys_to_virt(pml4[index] & VMM_ADDRESS_MASK), 1);
    }
    kernel_pagemap = (pagemap_t *)virt_to_phys(pml4);

    vmm_switch_pagemap(kernel_pagemap);
    serial_puts("[VMM] Paging active, kernel pagemap loaded.\n");
}

/* Pointer to the HHDM table entry that maps virt at some level (a 4 KiB, 2 MiB or 1 GiB leaf), or NULL. */
static uint64_t *hhdm_leaf(uint64_t virt) {
    uint64_t *table = phys_to_virt((uint64_t)kernel_pagemap);
    uint64_t indices[4] = { pml4_idx(virt), pdpt_idx(virt), pd_idx(virt), pt_idx(virt) };
    for (int level = 0; level < 4; level++) {
        uint64_t *entry = &table[indices[level]];
        if (!(*entry & VMM_PRESENT)) return NULL;
        if (level == 3 || (level > 0 && (*entry & VMM_HUGE))) return entry;
        table = phys_to_virt(*entry & VMM_ADDRESS_MASK);
    }
    return NULL;
}

void *vmm_map_firmware_memory(uint64_t phys, uint64_t size) {
    uint64_t first = phys & ~(VMM_PAGE_SIZE - 1);
    for (uint64_t page = first; page < phys + size; page += VMM_PAGE_SIZE)
        if (!hhdm_leaf(page + hhdm_off)) vmm_map_page(kernel_pagemap, page + hhdm_off, page, VMM_PRESENT | VMM_NX);
    return phys_to_virt(phys);
}

/* Limine's memory map is sorted by base, so a binary search finds the entry; reserved ranges may be device registers. */
static int physical_page_is_memory(uint64_t physical_address) {
    const struct limine_memmap_response *memory_map = limine_memmap_request.response;
    uint64_t low = 0, high = memory_map->entry_count;
    while (low < high) {
        uint64_t middle = low + (high - low) / 2;
        const struct limine_memmap_entry *entry = memory_map->entries[middle];
        if (physical_address < entry->base) high = middle;
        else if (physical_address >= entry->base + entry->length) low = middle + 1;
        else return entry->type == LIMINE_MEMMAP_USABLE || entry->type == LIMINE_MEMMAP_ACPI_RECLAIMABLE ||
                    entry->type == LIMINE_MEMMAP_ACPI_NVS || entry->type == LIMINE_MEMMAP_BOOTLOADER_RECLAIMABLE ||
                    entry->type == LIMINE_MEMMAP_KERNEL_AND_MODULES;
    }
    return 0;
}

void *vmm_map_firmware_region(uint64_t phys, uint64_t size) {
    uint64_t first = phys & ~(VMM_PAGE_SIZE - 1);
    for (uint64_t page = first; page < phys + size; page += VMM_PAGE_SIZE) {
        uint64_t *leaf = hhdm_leaf(page + hhdm_off);
        if (!leaf) {
            uint64_t cache = physical_page_is_memory(page) ? 0 : VMM_WRITE_THROUGH | VMM_CACHE_DISABLE;
            vmm_map_page(kernel_pagemap, page + hhdm_off, page, VMM_PRESENT | VMM_WRITABLE | VMM_NX | cache);
        } else if (!(*leaf & VMM_WRITABLE)) {
            *leaf |= VMM_WRITABLE;
            tlb_shootdown_page((uint64_t)kernel_pagemap, page + hhdm_off);
        }
    }
    return phys_to_virt(phys);
}

pagemap_t *vmm_new_identity_pagemap(uint64_t limit) {
    pagemap_t *pagemap = vmm_new_pagemap();
    uint64_t *pml4 = phys_to_virt((uint64_t)pagemap);
    for (uint64_t address = 0; address < limit; address += VMM_LARGE_PAGE_SIZE) {
        uint64_t *pdpt = get_or_create(pml4, pml4_idx(address), VMM_WRITABLE);
        uint64_t *pd   = get_or_create(pdpt, pdpt_idx(address), VMM_WRITABLE);
        pd[pd_idx(address)] = address | VMM_PRESENT | VMM_WRITABLE | VMM_HUGE;
    }
    return pagemap;
}

/* Walks one subtree: effective writable = AND along the path, executable = no NX anywhere on the path. */
static uint64_t check_subtree(const uint64_t *table, int level, uint64_t base, int writable, int executable) {
    uint64_t violations = 0;
    for (uint64_t index = 0; index < VMM_ENTRIES_PER_TABLE; index++) {
        uint64_t entry = table[index];
        if (!(entry & VMM_PRESENT)) continue;
        uint64_t virt = base | (index << (39 - 9 * level));
        if (level == 0 && index >= VMM_HIGHER_HALF_FIRST_ENTRY) virt |= VMM_SIGN_EXTENSION;
        int entry_writable = writable && (entry & VMM_WRITABLE);
        int entry_executable = executable && !(entry & VMM_NX);
        int leaf = level == 3 || (level > 0 && (entry & VMM_HUGE));
        if ((entry & VMM_USER) || (leaf && entry_writable && entry_executable)) {
            serial_puts("[VMM] W^X or user bit violation at ");
            serial_hex(virt);
            serial_puts("\n");
            violations++;
        }
        if (!leaf) violations += check_subtree(phys_to_virt(entry & VMM_ADDRESS_MASK), level + 1, virt, entry_writable,
                                               entry_executable);
    }
    return violations;
}

void vmm_check_kernel_mappings(void) {
    const uint64_t *pml4 = phys_to_virt((uint64_t)kernel_pagemap);
    uint64_t violations = 0;
    for (uint64_t index = 0; index < VMM_HIGHER_HALF_FIRST_ENTRY; index++)
        if (pml4[index]) violations++;
    violations += check_subtree(pml4, 0, 0, 1, 1);
    serial_puts(violations ? "[VMM] kernel page tables: violations found\n" : "OCARINA-WX-OK\n");
}
