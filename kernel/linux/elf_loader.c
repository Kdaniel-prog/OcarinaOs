#include "elf_loader.h"
#include "elf.h"
#include "../../kernel/mm/pmm.h"
#include "../../kernel/mm/vmm.h"
#include "../../hal/serial.h"
#include <stdint.h>
#include <stddef.h>

#define PAGE_SIZE 4096ULL

// ── Inline memory helpers (freestanding – no string.h) ───────────────────────

static void mem_zero(void *dst, size_t n) {
    uint8_t *p = dst;
    for (size_t i = 0; i < n; i++) p[i] = 0;
}

static void mem_copy(void *dst, const void *src, size_t n) {
    uint8_t       *d = dst;
    const uint8_t *s = src;
    for (size_t i = 0; i < n; i++) d[i] = s[i];
}

// ── Helpers ───────────────────────────────────────────────────────────────────

static inline uint64_t page_align_down(uint64_t v) { return v & ~(PAGE_SIZE - 1); }
static inline uint64_t page_align_up(uint64_t v)   { return (v + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1); }

// Map 'num_pages' freshly allocated physical pages at 'virt_base' in 'pml4'.
// Returns a kernel-accessible pointer to the first page, or NULL on OOM.
static void *map_pages(pagemap_t *pml4, uint64_t virt_base,
                       size_t num_pages, uint64_t vmm_flags) {
    void *first_virt = NULL;
    for (size_t i = 0; i < num_pages; i++) {
        void *phys = pmm_alloc();
        if (!phys) return NULL;
        uint64_t virt = virt_base + i * PAGE_SIZE;
        vmm_map_page(pml4, virt, (uint64_t)phys, vmm_flags);
        // Zero the page via HHDM
        void *kv = phys_to_virt((uint64_t)phys);
        mem_zero(kv, PAGE_SIZE);
        if (i == 0) first_virt = kv;
    }
    return first_virt;
}

// ── Public API ────────────────────────────────────────────────────────────────

int elf_load(const void *elf_data, size_t elf_size,
             pagemap_t *pml4, elf_load_result_t *out) {

    if (!elf_data || elf_size < sizeof(elf64_ehdr_t)) return -1;

    const elf64_ehdr_t *ehdr = (const elf64_ehdr_t *)elf_data;

    // Validate magic
    if (ehdr->e_ident[0] != ELFMAG0 || ehdr->e_ident[1] != ELFMAG1 ||
        ehdr->e_ident[2] != ELFMAG2 || ehdr->e_ident[3] != ELFMAG3) {
        serial_puts("[ELF] Bad magic.\n");
        return -2;
    }
    if (ehdr->e_ident[4] != ELFCLASS64) {
        serial_puts("[ELF] Not a 64-bit ELF.\n");
        return -3;
    }
    if (ehdr->e_machine != EM_X86_64) {
        serial_puts("[ELF] Not x86-64.\n");
        return -4;
    }
    if (ehdr->e_type != ET_EXEC && ehdr->e_type != ET_DYN) {
        serial_puts("[ELF] Not an executable or shared object.\n");
        return -5;
    }
    if (ehdr->e_phentsize < sizeof(elf64_phdr_t) || ehdr->e_phnum == 0) {
        serial_puts("[ELF] No program headers.\n");
        return -6;
    }

    // For PIE (ET_DYN) we load at base 0 for now (position-independent already)
    uint64_t load_base = 0;

    uint64_t brk_end = 0;   // track highest virtual address loaded

    const elf64_phdr_t *phdrs =
        (const elf64_phdr_t *)((const uint8_t *)elf_data + ehdr->e_phoff);

    for (uint16_t i = 0; i < ehdr->e_phnum; i++) {
        const elf64_phdr_t *ph = &phdrs[i];
        if (ph->p_type != PT_LOAD) continue;
        if (ph->p_memsz == 0)      continue;

        uint64_t vaddr_start = page_align_down(load_base + ph->p_vaddr);
        uint64_t vaddr_end   = page_align_up  (load_base + ph->p_vaddr + ph->p_memsz);
        size_t   num_pages   = (size_t)((vaddr_end - vaddr_start) / PAGE_SIZE);

        // Determine page flags
        uint64_t flags = VMM_USER;
        if (ph->p_flags & PF_W) flags |= VMM_WRITABLE;
        // NX for non-executable segments
        if (!(ph->p_flags & PF_X)) flags |= VMM_NX;

        // Allocate and map pages (zeroed)
        if (!map_pages(pml4, vaddr_start, num_pages, flags)) {
            serial_puts("[ELF] OOM while mapping segment.\n");
            return -7;
        }

        // Copy file image into the mapped pages (accessible via HHDM walk)
        if (ph->p_filesz > 0) {
            const uint8_t *src = (const uint8_t *)elf_data + ph->p_offset;
            uint64_t       dst_virt = load_base + ph->p_vaddr;
            size_t         copy_len = (size_t)ph->p_filesz;

            // Write page by page through HHDM (the user pagemap is not active here).
            // PTE_ADDR_MASK strips ALL flag bits (0-11 and 52-63, including NXE bit 63).
            #define PTE_ADDR_MASK 0x000FFFFFFFFFF000ULL
            for (size_t off = 0; off < copy_len; ) {
                uint64_t page_virt = page_align_down(dst_virt + off);
                uint64_t *pml4v = phys_to_virt((uint64_t)pml4);
                uint64_t idx4 = (page_virt >> 39) & 0x1FF;
                uint64_t idx3 = (page_virt >> 30) & 0x1FF;
                uint64_t idx2 = (page_virt >> 21) & 0x1FF;
                uint64_t idx1 = (page_virt >> 12) & 0x1FF;
                uint64_t *pdpt    = phys_to_virt(pml4v[idx4] & PTE_ADDR_MASK);
                uint64_t *pd      = phys_to_virt(pdpt[idx3]  & PTE_ADDR_MASK);
                uint64_t *pt      = phys_to_virt(pd[idx2]    & PTE_ADDR_MASK);
                uint8_t  *page_kv = phys_to_virt(pt[idx1]    & PTE_ADDR_MASK);

                uint64_t page_off  = (dst_virt + off) & (PAGE_SIZE - 1);
                size_t   chunk     = PAGE_SIZE - (size_t)page_off;
                if (chunk > copy_len - off) chunk = copy_len - off;

                mem_copy(page_kv + page_off, src + off, chunk);
                off += chunk;
            }
        }
        // BSS (memsz > filesz) is already zeroed from map_pages

        if (vaddr_end > brk_end) brk_end = vaddr_end;
    }

    out->entry       = load_base + ehdr->e_entry;
    out->load_base   = load_base;
    out->phdr_vaddr  = load_base + ehdr->e_phoff;
    out->phdr_count  = ehdr->e_phnum;
    out->brk_start   = brk_end;

    return 0;
}
