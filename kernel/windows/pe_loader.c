#include "pe_loader.h"
#include "pe.h"
#include "../../kernel/mm/pmm.h"
#include "../../kernel/mm/vmm.h"
#include "../../hal/serial.h"
#include <stdint.h>
#include <stddef.h>

#define PAGE_SIZE 4096ULL

// Strip all flag bits from a PTE to get the physical address.
#define PTE_ADDR_MASK 0x000FFFFFFFFFF000ULL

// ── Inline helpers (freestanding – no string.h) ───────────────────────────────

static void pe_mem_zero(void *dst, size_t n) {
    uint8_t *p = dst;
    for (size_t i = 0; i < n; i++) p[i] = 0;
}

static void pe_mem_copy(void *dst, const void *src, size_t n) {
    uint8_t       *d = dst;
    const uint8_t *s = src;
    for (size_t i = 0; i < n; i++) d[i] = s[i];
}

static uint64_t pe_page_up(uint64_t v) {
    return (v + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
}

// Allocate and map 'num_pages' zeroed physical pages at 'virt_base'.
static int map_section_pages(pagemap_t *pm, uint64_t virt_base,
                              size_t num_pages, uint64_t vmm_flags) {
    for (size_t i = 0; i < num_pages; i++) {
        void *phys = pmm_alloc();
        if (!phys) return -1;
        uint64_t virt = virt_base + i * PAGE_SIZE;
        vmm_map_page(pm, virt, (uint64_t)phys, vmm_flags);
        pe_mem_zero(phys_to_virt((uint64_t)phys), PAGE_SIZE);
    }
    return 0;
}

// Copy 'len' bytes from 'src' (kernel accessible) into the user virtual address
// 'dst_va' in pagemap 'pm', walking the page tables via HHDM.
static void copy_to_user_va(pagemap_t *pm, uint64_t dst_va,
                              const uint8_t *src, size_t len) {
    size_t off = 0;
    while (off < len) {
        uint64_t page_va  = dst_va + off;
        uint64_t page_base = page_va & ~(PAGE_SIZE - 1);
        uint64_t page_off  = page_va & (PAGE_SIZE - 1);

        // Walk the 4-level page table via HHDM
        uint64_t *pml4v = phys_to_virt((uint64_t)pm);
        uint64_t idx4 = (page_base >> 39) & 0x1FF;
        uint64_t idx3 = (page_base >> 30) & 0x1FF;
        uint64_t idx2 = (page_base >> 21) & 0x1FF;
        uint64_t idx1 = (page_base >> 12) & 0x1FF;

        uint64_t *pdpt   = phys_to_virt(pml4v[idx4] & PTE_ADDR_MASK);
        uint64_t *pd     = phys_to_virt(pdpt[idx3]  & PTE_ADDR_MASK);
        uint64_t *pt     = phys_to_virt(pd[idx2]    & PTE_ADDR_MASK);
        uint8_t  *page_k = phys_to_virt(pt[idx1]    & PTE_ADDR_MASK);

        size_t chunk = PAGE_SIZE - (size_t)page_off;
        if (chunk > len - off) chunk = len - off;

        pe_mem_copy(page_k + page_off, src + off, chunk);
        off += chunk;
    }
}

// ── Public API ────────────────────────────────────────────────────────────────

int pe_load(const void *data, size_t size, pagemap_t *pm, pe_load_result_t *out) {
    if (!data || size < sizeof(IMAGE_DOS_HEADER)) {
        serial_puts("[PE] File too small.\n");
        return -1;
    }

    // Validate DOS header
    const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)data;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
        serial_puts("[PE] Bad MZ signature.\n");
        return -2;
    }
    if ((uint32_t)dos->e_lfanew + sizeof(IMAGE_NT_HEADERS64) > size) {
        serial_puts("[PE] e_lfanew out of range.\n");
        return -3;
    }

    // Validate NT header
    const IMAGE_NT_HEADERS64 *nt =
        (const IMAGE_NT_HEADERS64 *)((const uint8_t *)data + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) {
        serial_puts("[PE] Bad PE signature.\n");
        return -4;
    }
    if (nt->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64) {
        serial_puts("[PE] Not AMD64.\n");
        return -5;
    }
    if (nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        serial_puts("[PE] Not PE32+.\n");
        return -6;
    }

    uint64_t image_base = nt->OptionalHeader.ImageBase;
    uint16_t num_sections = nt->FileHeader.NumberOfSections;

    // Section table follows the optional header
    const IMAGE_SECTION_HEADER *sections =
        (const IMAGE_SECTION_HEADER *)((const uint8_t *)&nt->OptionalHeader
                                       + nt->FileHeader.SizeOfOptionalHeader);

    // Load each section into the user pagemap
    for (uint16_t i = 0; i < num_sections; i++) {
        const IMAGE_SECTION_HEADER *sec = &sections[i];

        uint32_t virt_size = sec->VirtualSize;
        uint32_t raw_size  = sec->SizeOfRawData;
        if (virt_size == 0 && raw_size == 0) continue;

        uint64_t va_start = image_base + sec->VirtualAddress;
        uint64_t va_end   = va_start + (virt_size > raw_size ? virt_size : raw_size);
        size_t   npages   = (size_t)(pe_page_up(va_end - (va_start & ~(PAGE_SIZE-1)))
                                     / PAGE_SIZE);

        // Determine page permissions from section characteristics
        uint64_t flags = VMM_USER;
        if (sec->Characteristics & IMAGE_SCN_MEM_WRITE)   flags |= VMM_WRITABLE;
        if (!(sec->Characteristics & IMAGE_SCN_MEM_EXECUTE)) flags |= VMM_NX;

        uint64_t va_base = va_start & ~(PAGE_SIZE - 1);
        if (map_section_pages(pm, va_base, npages, flags) != 0) {
            serial_puts("[PE] OOM mapping section.\n");
            return -7;
        }

        // Copy raw data into the mapped pages
        if (raw_size > 0 && sec->PointerToRawData != 0) {
            if ((uint64_t)sec->PointerToRawData + raw_size > size) {
                serial_puts("[PE] Section data out of bounds.\n");
                return -8;
            }
            const uint8_t *src = (const uint8_t *)data + sec->PointerToRawData;
            uint32_t copy_len  = raw_size < virt_size ? raw_size : virt_size;
            copy_to_user_va(pm, va_start, src, copy_len);
        }
        // Remainder (BSS or padding) is already zeroed by map_section_pages
    }

    out->entry         = image_base + nt->OptionalHeader.AddressOfEntryPoint;
    out->image_base    = image_base;
    out->stack_reserve = nt->OptionalHeader.SizeOfStackReserve;
    out->stack_commit  = nt->OptionalHeader.SizeOfStackCommit;

    return 0;
}
