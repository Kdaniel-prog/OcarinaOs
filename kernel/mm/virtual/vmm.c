#include "vmm.h"
#include "mm/physical/pmm.h"
#include "lib/memory.h"
#include "hal/platform/serial.h"
#include "mm/heap/heap.h"
#include "hal/cpu/spinlock.h"
#include "hal/cpu/smp/tlb.h"
#include "hal/platform/limine/limine_requests.h"
#include "lib/data_structures/range_tree.h"
#include "core/panic/panic.h"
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

/* A zeroed page table (HHDM pointer), or NULL when memory is exhausted. */
static uint64_t *table_allocate(void) {
    uint64_t physical = (uint64_t)pmm_alloc();
    if (!physical) return NULL;
    uint64_t *table = phys_to_virt(physical);
    for (int index = 0; index < VMM_ENTRIES_PER_TABLE; index++) table[index] = 0;
    return table;
}

/* Boot and user page tables: running out of memory here is fatal. */
static uint64_t *table_allocate_or_panic(void) {
    uint64_t *table = table_allocate();
    if (table) return table;
    kernel_panic("out of memory for a page table");
}

// ── Page table index extraction ───────────────────────────────────────────────

static inline uint64_t pml4_idx(uint64_t virt) { return (virt >> 39) & 0x1FF; }
static inline uint64_t pdpt_idx(uint64_t virt)  { return (virt >> 30) & 0x1FF; }
static inline uint64_t pd_idx(uint64_t virt)    { return (virt >> 21) & 0x1FF; }
static inline uint64_t pt_idx(uint64_t virt)    { return (virt >> 12) & 0x1FF; }

// ── Get or create next-level page table ───────────────────────────────────────

typedef enum { PTE_LOOKUP, PTE_CREATE, PTE_TRY_CREATE } pte_create_t;

/* Faults of one space race here: the first CPU to link a table wins, the others free theirs; NULL without memory. */
static uint64_t *link_table(uint64_t *table, uint64_t idx, uint64_t flags) {
    uint64_t entry = __atomic_load_n(&table[idx], __ATOMIC_ACQUIRE);
    if (entry & VMM_PRESENT) return phys_to_virt(entry & VMM_ADDRESS_MASK);
    uint64_t *child = table_allocate();
    if (!child) return NULL;
    uint64_t linked = virt_to_phys(child) | VMM_PRESENT | flags;
    if (__atomic_compare_exchange_n(&table[idx], &entry, linked, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return child;
    pmm_free((void *)virt_to_phys(child));
    return phys_to_virt(entry & VMM_ADDRESS_MASK);
}

static uint64_t *get_or_create(uint64_t *table, uint64_t idx, uint64_t flags) {
    uint64_t *child = link_table(table, idx, flags);
    if (child) return child;
    kernel_panic("out of memory for a page table");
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

/* Walks to the PTE of virt; a missing table ends the walk, is created, or is tried (NULL without memory). */
static uint64_t *pte_walk(pagemap_t *pml4_phys, uint64_t virt, pte_create_t create) {
    uint64_t *table = phys_to_virt((uint64_t)pml4_phys);
    uint64_t indices[3] = { pml4_idx(virt), pdpt_idx(virt), pd_idx(virt) };
    for (int level = 0; level < 3 && table; level++) {
        uint64_t entry = __atomic_load_n(&table[indices[level]], __ATOMIC_ACQUIRE);
        if (entry & VMM_PRESENT) table = phys_to_virt(entry & VMM_ADDRESS_MASK);
        else if (create == PTE_LOOKUP) return NULL;
        else if (create == PTE_CREATE) table = get_or_create(table, indices[level], table_flags_for(virt));
        else table = link_table(table, indices[level], table_flags_for(virt));
    }
    return table ? &table[pt_idx(virt)] : NULL;
}

uint64_t *vmm_get_pte(pagemap_t *pml4_phys, uint64_t virt, int create) {
    return pte_walk(pml4_phys, virt, create ? PTE_CREATE : PTE_LOOKUP);
}

uint64_t *vmm_try_create_pte(pagemap_t *pml4_phys, uint64_t virt) { return pte_walk(pml4_phys, virt, PTE_TRY_CREATE); }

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
    uint64_t *pml4 = table_allocate_or_panic();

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

// ── MMIO window: ioremap and iounmap (see docs/kernel/memory.md, "Device memory") ──

#define GIGABYTE                 0x40000000ULL
#define MMIO_UNCACHED            (VMM_CACHE_DISABLE | VMM_WRITE_THROUGH)   /* PAT entry 3: UC */
#define MMIO_SELF_TEST_PHYSICAL  0x4000000000ULL   /* 256 GiB: above the RAM of every test machine, never touched */
#define MMIO_SELF_TEST_BAR_SIZE  (2 * GIGABYTE)
#define MMIO_SELF_TEST_ROUNDS    100
#define MMIO_SELF_TEST_TOO_LARGE (MMIO_WINDOW_END - MMIO_WINDOW_BASE + VMM_PAGE_SIZE)
#define MMIO_SELF_TEST_OFFSET    0x123

static spinlock_t   mmio_lock = SPINLOCK_INITIALIZER;
static range_tree_t mmio_ranges;            /* reserved virtual ranges, largest gap per subtree */
static uint64_t    *mmio_directory_pointers;   /* the window's PDPT, created at boot so every pagemap shares it */
static uint64_t     mmio_table_pages;       /* page tables below it, for the self-test */

/* Leaf flags of a 4 KiB (large = 0) or 2 MiB page; write-combining is PAT entry 5 (PAT bit + PWT). */
static uint64_t mmio_leaf_flags(int large, int write_combining) {
    uint64_t flags = VMM_PRESENT | VMM_WRITABLE | VMM_NX | (large ? VMM_HUGE : 0);
    if (!write_combining) return flags | MMIO_UNCACHED;
    return flags | VMM_WRITE_THROUGH | (large ? VMM_PAT_LARGE : VMM_PAT_SMALL);
}

static uint64_t *mmio_child_table(uint64_t *table, uint64_t index) {
    if (table[index] & VMM_PRESENT) return phys_to_virt(table[index] & VMM_ADDRESS_MASK);
    uint64_t *child = table_allocate();
    if (!child) return NULL;
    table[index] = virt_to_phys(child) | VMM_PRESENT | VMM_WRITABLE;
    mmio_table_pages++;
    return child;
}

/* Maps [virtual, + length) to physical; both have the same offset in 2 MiB, so aligned blocks get one large page. */
static int mmio_map_range(uint64_t virtual, uint64_t physical, uint64_t length, int write_combining) {
    for (uint64_t offset = 0; offset < length; ) {
        uint64_t address = virtual + offset;
        uint64_t *directory = mmio_child_table(mmio_directory_pointers, pdpt_idx(address));
        if (!directory) return 0;
        if (!(address & (VMM_LARGE_PAGE_SIZE - 1)) && length - offset >= VMM_LARGE_PAGE_SIZE &&
            !(directory[pd_idx(address)] & VMM_PRESENT)) {
            directory[pd_idx(address)] = (physical + offset) | mmio_leaf_flags(1, write_combining);
            offset += VMM_LARGE_PAGE_SIZE;
            continue;
        }
        uint64_t *table = mmio_child_table(directory, pd_idx(address));
        if (!table) return 0;
        table[pt_idx(address)] = (physical + offset) | mmio_leaf_flags(0, write_combining);
        offset += VMM_PAGE_SIZE;
    }
    return 1;
}

static uint64_t *mmio_directory(uint64_t address) {
    uint64_t entry = mmio_directory_pointers[pdpt_idx(address)];
    return entry & VMM_PRESENT ? phys_to_virt(entry & VMM_ADDRESS_MASK) : NULL;
}

/* Clears every leaf of the range, skipping absent tables. */
static void mmio_clear_range(uint64_t start, uint64_t end) {
    for (uint64_t address = start; address < end; ) {
        uint64_t *directory = mmio_directory(address);
        if (!directory) { address = (address | (GIGABYTE - 1)) + 1; continue; }
        uint64_t *entry = &directory[pd_idx(address)];
        if (!(*entry & VMM_PRESENT) || (*entry & VMM_HUGE)) {
            *entry = 0;   /* a large page lies wholly inside the range that created it */
            address = (address | (VMM_LARGE_PAGE_SIZE - 1)) + 1;
            continue;
        }
        ((uint64_t *)phys_to_virt(*entry & VMM_ADDRESS_MASK))[pt_idx(address)] = 0;
        address += VMM_PAGE_SIZE;
    }
}

static int table_empty(const uint64_t *table) {
    for (uint64_t index = 0; index < VMM_ENTRIES_PER_TABLE; index++)
        if (table[index] & VMM_PRESENT) return 0;
    return 1;
}

/* Frees the page tables of the range that no other mapping uses; only after the TLB flush. */
static void mmio_free_empty_tables(uint64_t start, uint64_t end) {
    for (uint64_t block = start & ~(VMM_LARGE_PAGE_SIZE - 1); block < end; block += VMM_LARGE_PAGE_SIZE) {
        uint64_t *directory = mmio_directory(block);
        uint64_t *entry = directory ? &directory[pd_idx(block)] : NULL;
        if (!entry || !(*entry & VMM_PRESENT) || (*entry & VMM_HUGE)) continue;
        if (!table_empty(phys_to_virt(*entry & VMM_ADDRESS_MASK))) continue;
        pmm_free((void *)(*entry & VMM_ADDRESS_MASK));
        *entry = 0;
        mmio_table_pages--;
    }
    for (uint64_t gigabyte = start & ~(GIGABYTE - 1); gigabyte < end; gigabyte += GIGABYTE) {
        uint64_t *directory = mmio_directory(gigabyte);
        if (!directory || !table_empty(directory)) continue;
        pmm_free((void *)virt_to_phys(directory));
        mmio_directory_pointers[pdpt_idx(gigabyte)] = 0;
        mmio_table_pages--;
    }
}

/* Clears the leaves, waits until no CPU caches them, then frees the tables and the virtual range. */
static void mmio_release(range_node_t *node) {
    uint64_t flags = spinlock_acquire_save(&mmio_lock);
    mmio_clear_range(node->start, node->end);
    spinlock_release_restore(&mmio_lock, flags);
    tlb_shootdown_kernel_range(node->start, node->end);
    flags = spinlock_acquire_save(&mmio_lock);
    mmio_free_empty_tables(node->start, node->end);
    range_tree_remove(&mmio_ranges, node);
    spinlock_release_restore(&mmio_lock, flags);
    kfree(node);
}

/* Shared kernel VA for scattered RAM. Cache attributes must agree with the direct map. */
void *vmm_map_page_array(const uint64_t *physical, uint32_t count, uint64_t memory_type) {
    if (!physical || !count) return NULL;
    range_gap_request_t request = {
        .length = (uint64_t)count * VMM_PAGE_SIZE, .alignment = VMM_PAGE_SIZE,
        .lowest = MMIO_WINDOW_BASE, .highest = MMIO_WINDOW_END,
    };
    range_node_t *node = kmalloc(sizeof(*node));
    if (!node) return NULL;
    uint64_t flags = spinlock_acquire_save(&mmio_lock);
    uint64_t start = range_tree_find_gap(&mmio_ranges, &request);
    uint32_t index = 0;
    if (start) {
        *node = (range_node_t){ .start = start, .end = start + request.length };
        range_tree_insert(&mmio_ranges, node);
        for (; index < count; index++) {
            if (!physical[index] || (physical[index] & ~VMM_ADDRESS_MASK)) break;
            uint64_t address = start + (uint64_t)index * VMM_PAGE_SIZE;
            uint64_t *directory = mmio_child_table(mmio_directory_pointers, pdpt_idx(address));
            if (!directory || (directory[pd_idx(address)] & VMM_HUGE)) break;
            uint64_t *table = mmio_child_table(directory, pd_idx(address));
            if (!table) break;
            table[pt_idx(address)] = physical[index] | VMM_PRESENT | VMM_WRITABLE | VMM_NX |
                                     (memory_type & (VMM_WRITE_THROUGH | VMM_CACHE_DISABLE | VMM_PAT_SMALL));
        }
    }
    spinlock_release_restore(&mmio_lock, flags);
    if (!start) { kfree(node); return NULL; }
    if (index != count) { mmio_release(node); return NULL; }
    return (void *)start;
}

/* Device mappings always use PWT. Only write-back RAM aliases can be converted back to pages. */
uint64_t vmm_page_array_physical(const void *address) {
    uint64_t target = (uint64_t)address;
    if (target < MMIO_WINDOW_BASE || target >= MMIO_WINDOW_END) return 0;
    uint64_t flags = spinlock_acquire_save(&mmio_lock);
    uint64_t *directory = mmio_directory(target);
    uint64_t entry = directory ? directory[pd_idx(target)] : 0;
    uint64_t physical = 0;
    if ((entry & (VMM_PRESENT | VMM_HUGE)) == VMM_PRESENT) {
        uint64_t *table = phys_to_virt(entry & VMM_ADDRESS_MASK);
        uint64_t leaf = table[pt_idx(target)];
        if ((leaf & (VMM_PRESENT | VMM_WRITE_THROUGH | VMM_CACHE_DISABLE | VMM_PAT_SMALL)) == VMM_PRESENT)
            physical = leaf & VMM_ADDRESS_MASK;
    }
    spinlock_release_restore(&mmio_lock, flags);
    return physical;
}

static void *mmio_map(uint64_t physical, uint64_t size, int write_combining) {
    uint64_t physical_base = physical & ~(VMM_PAGE_SIZE - 1);
    uint64_t physical_end = (physical + size + VMM_PAGE_SIZE - 1) & ~(VMM_PAGE_SIZE - 1);
    if (!size || physical_end <= physical_base) return NULL;
    uint64_t length = physical_end - physical_base;
    int large = length >= VMM_LARGE_PAGE_SIZE;
    uint64_t head = large ? physical_base & (VMM_LARGE_PAGE_SIZE - 1) : 0;   /* virtual and physical share the 2 MiB offset */
    range_node_t *node = kmalloc(sizeof(range_node_t));
    if (!node) return NULL;
    range_gap_request_t request = {
        .length = length + head, .alignment = large ? VMM_LARGE_PAGE_SIZE : VMM_PAGE_SIZE,
        .lowest = MMIO_WINDOW_BASE, .highest = MMIO_WINDOW_END,
    };
    uint64_t flags = spinlock_acquire_save(&mmio_lock);
    uint64_t start = request.length >= length ? range_tree_find_gap(&mmio_ranges, &request) : 0;
    int mapped = 0;
    if (start) {
        *node = (range_node_t){ .start = start, .end = start + request.length };
        range_tree_insert(&mmio_ranges, node);
        mapped = mmio_map_range(start + head, physical_base, length, write_combining);
    }
    spinlock_release_restore(&mmio_lock, flags);
    if (!start) { kfree(node); return NULL; }
    if (!mapped) { mmio_release(node); return NULL; }
    return (void *)(start + head + (physical - physical_base));
}

void *vmm_map_mmio(uint64_t physical, uint64_t size) { return mmio_map(physical, size, 0); }
void *vmm_map_mmio_write_combining(uint64_t physical, uint64_t size) { return mmio_map(physical, size, 1); }

void vmm_unmap_mmio(volatile void *address) {
    uint64_t flags = spinlock_acquire_save(&mmio_lock);
    range_node_t *node = range_tree_find(&mmio_ranges, (uint64_t)address);
    spinlock_release_restore(&mmio_lock, flags);
    if (node) mmio_release(node);
}

/* A write-combining 2 MiB leaf maps address. */
static int mmio_large_write_combining(uint64_t address) {
    uint64_t *directory = mmio_directory(address);
    uint64_t entry = directory ? directory[pd_idx(address)] : 0;
    uint64_t expected = VMM_PRESENT | VMM_HUGE | VMM_PAT_LARGE | VMM_WRITE_THROUGH;
    return (entry & (expected | VMM_CACHE_DISABLE)) == expected;
}

static int mmio_self_test_rounds(void) {
    for (int round = 0; round < MMIO_SELF_TEST_ROUNDS; round++) {
        uint64_t bar = (uint64_t)vmm_map_mmio_write_combining(MMIO_SELF_TEST_PHYSICAL, MMIO_SELF_TEST_BAR_SIZE);
        int passed = bar && mmio_large_write_combining(bar) &&
                     mmio_large_write_combining(bar + MMIO_SELF_TEST_BAR_SIZE - VMM_LARGE_PAGE_SIZE);
        if (bar) vmm_unmap_mmio((void *)bar);
        if (!passed) return 0;
    }
    return 1;
}

void vmm_mmio_self_test(void) {
    uint64_t tables_before = mmio_table_pages;
    int rounds = mmio_self_test_rounds();
    uint64_t registers = (uint64_t)vmm_map_mmio(MMIO_SELF_TEST_PHYSICAL + MMIO_SELF_TEST_OFFSET, sizeof(uint32_t));
    int small = registers && (registers & (VMM_PAGE_SIZE - 1)) == MMIO_SELF_TEST_OFFSET;
    if (registers) vmm_unmap_mmio((void *)registers);
    int refused = vmm_map_mmio(MMIO_SELF_TEST_PHYSICAL, MMIO_SELF_TEST_TOO_LARGE) == NULL;
    int passed = rounds && small && refused && mmio_table_pages == tables_before;
    serial_puts(passed ? "OCARINA-IOREMAP-OK\n" : "[VMM] ioremap self-test FAILED\n");
}

// ── Init ─────────────────────────────────────────────────────────────────────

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
    serial_puts("0x");
    serial_put_hex(hhdm_offset, 16);
    serial_puts("\n");

    uint64_t cr3;
    __asm__ volatile ("mov %%cr3, %0" : "=r"(cr3));
    uint64_t *limine_pml4 = phys_to_virt(cr3 & VMM_ADDRESS_MASK);

    // Kernel PML4: only the higher half (no lower-half identity map); everything except the kernel image is never executed.
    uint64_t *pml4 = table_allocate_or_panic();
    for (uint64_t index = VMM_HIGHER_HALF_FIRST_ENTRY; index < VMM_ENTRIES_PER_TABLE; index++) {
        pml4[index] = limine_pml4[index] & ~VMM_USER;
        if (!(pml4[index] & VMM_PRESENT)) continue;
        if (index != pml4_idx(KERNEL_BASE)) pml4[index] |= VMM_NX;
        clear_user_bits(phys_to_virt(pml4[index] & VMM_ADDRESS_MASK), 1);
    }
    mmio_directory_pointers = get_or_create(pml4, pml4_idx(MMIO_WINDOW_BASE), VMM_WRITABLE);
    range_tree_initialize(&mmio_ranges, MMIO_WINDOW_BASE);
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
            tlb_shootdown_kernel_range(page + hhdm_off, page + hhdm_off + VMM_PAGE_SIZE);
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
            serial_puts("0x");
            serial_put_hex(virt, 16);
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

#define LEVEL_COUNT 4
#define PML4_SHIFT  39
#define LEVEL_SHIFT 9

/* Visits the present leaf entries of [walk->start, walk->end) under table; absent subtrees cost one check each. */
static void walk_table(page_table_walk_t *walk, uint64_t *table, int level, uint64_t base) {
    uint64_t shift = PML4_SHIFT - LEVEL_SHIFT * (uint64_t)level;
    uint64_t first = walk->start > base ? (walk->start - base) >> shift : 0;
    for (uint64_t index = first; index < VMM_ENTRIES_PER_TABLE && !walk->stopped; index++) {
        uint64_t address = base + (index << shift);
        if (address >= walk->end) return;
        uint64_t entry = table[index];
        if (level == LEVEL_COUNT - 1) {
            if ((entry & VMM_PRESENT) || (entry && walk->non_present)) walk->visit(walk, &table[index], address);
        } else if (entry & VMM_PRESENT) {
            walk_table(walk, phys_to_virt(entry & VMM_ADDRESS_MASK), level + 1, address);
        }
    }
}

void vmm_walk_range(page_table_walk_t *walk) {
    walk_table(walk, phys_to_virt((uint64_t)walk->pagemap), 0, 0);
}
