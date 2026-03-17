#include "elf_loader.h"
#include "elf.h"
#include "../../kernel/mm/pmm.h"
#include "../../kernel/mm/vmm.h"
#include "platform/serial.h"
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

int elf_load_at(const void *elf_data, size_t elf_size,
                pagemap_t *pml4, uint64_t explicit_base,
                elf_load_result_t *out) {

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

    // ET_EXEC: absolute addresses, ignore base.
    // ET_DYN with explicit_base != 0: use that base (e.g. loading ld.so).
    // ET_DYN with explicit_base == 0: use 0 (existing PIE behaviour).
    uint64_t load_base = (ehdr->e_type == ET_DYN && explicit_base != 0)
                         ? explicit_base : 0;

    uint64_t brk_end = 0;   // track highest virtual address loaded

    const elf64_phdr_t *phdrs =
        (const elf64_phdr_t *)((const uint8_t *)elf_data + ehdr->e_phoff);

    /* Scan for PT_INTERP first */
    out->interp[0] = '\0';
    for (uint16_t i = 0; i < ehdr->e_phnum; i++) {
        const elf64_phdr_t *ph = &phdrs[i];
        if (ph->p_type == 3 /* PT_INTERP */ && ph->p_filesz > 0) {
            const char *interp_str = (const char *)elf_data + ph->p_offset;
            size_t len = ph->p_filesz;
            if (len >= sizeof(out->interp)) len = sizeof(out->interp) - 1;
            for (size_t k = 0; k < len; k++) out->interp[k] = interp_str[k];
            out->interp[len] = '\0';
            break;
        }
    }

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

int elf_load(const void *elf_data, size_t elf_size,
             pagemap_t *pml4, elf_load_result_t *out) {
    return elf_load_at(elf_data, elf_size, pml4, 0, out);
}

/* ── Stack helper ─────────────────────────────────────────────────────────── */

/* Walk the user pagemap and return a kernel-virtual pointer to a user virtual
 * address (must be within an already-mapped page). */
static uint8_t *uva_to_kva(pagemap_t *pml4, uint64_t uva) {
    #define PTE_ADDR_MASK2 0x000FFFFFFFFFF000ULL
    uint64_t *pml4v = phys_to_virt((uint64_t)pml4);
    uint64_t idx4 = (uva >> 39) & 0x1FF;
    uint64_t idx3 = (uva >> 30) & 0x1FF;
    uint64_t idx2 = (uva >> 21) & 0x1FF;
    uint64_t idx1 = (uva >> 12) & 0x1FF;
    if (!(pml4v[idx4] & 1)) return (void*)0;
    uint64_t *pdpt = phys_to_virt(pml4v[idx4] & PTE_ADDR_MASK2);
    if (!(pdpt[idx3] & 1)) return (void*)0;
    uint64_t *pd   = phys_to_virt(pdpt[idx3]  & PTE_ADDR_MASK2);
    if (!(pd[idx2]   & 1)) return (void*)0;
    uint64_t *pt   = phys_to_virt(pd[idx2]    & PTE_ADDR_MASK2);
    if (!(pt[idx1]   & 1)) return (void*)0;
    uint8_t  *page = phys_to_virt(pt[idx1]    & PTE_ADDR_MASK2);
    return page + (uva & 0xFFF);
    #undef PTE_ADDR_MASK2
}

/* Write a 64-bit value at a user virtual address (through HHDM). */
static void write_u64_uva(pagemap_t *pml4, uint64_t uva, uint64_t val) {
    uint8_t *kp = uva_to_kva(pml4, uva);
    if (!kp) return;
    kp[0] = (uint8_t)(val);
    kp[1] = (uint8_t)(val >> 8);
    kp[2] = (uint8_t)(val >> 16);
    kp[3] = (uint8_t)(val >> 24);
    kp[4] = (uint8_t)(val >> 32);
    kp[5] = (uint8_t)(val >> 40);
    kp[6] = (uint8_t)(val >> 48);
    kp[7] = (uint8_t)(val >> 56);
}

/* Copy a string into user memory at uva, return bytes written (including NUL). */
static size_t write_str_uva(pagemap_t *pml4, uint64_t uva, const char *s) {
    size_t i = 0;
    while (s[i]) {
        uint8_t *kp = uva_to_kva(pml4, uva + i);
        if (!kp) break;
        *kp = (uint8_t)s[i];
        i++;
    }
    uint8_t *kp = uva_to_kva(pml4, uva + i);
    if (kp) *kp = 0;
    return i + 1;
}

/* Auxiliary vector entry */
#define AT_NULL     0
#define AT_PHDR     3
#define AT_PHENT    4
#define AT_PHNUM    5
#define AT_PAGESZ   6
#define AT_BASE     7
#define AT_FLAGS    8
#define AT_ENTRY    9
#define AT_UID      11
#define AT_EUID     12
#define AT_GID      13
#define AT_EGID     14
#define AT_SECURE   23
#define AT_RANDOM   25

uint64_t elf_setup_stack(pagemap_t *pml4,
                         uint64_t   stack_top,
                         const char *const *argv,
                         const char *const *envp,
                         const elf_load_result_t *main_res,
                         uint64_t   interp_base) {

    /* Count argv / envp */
    int argc = 0;
    while (argv && argv[argc]) argc++;
    int envc = 0;
    while (envp && envp[envc]) envc++;

    /* --- Phase 1: place strings in user memory just below stack_top --- */
    /* We use a "string cursor" that starts near the top and grows downward. */
    uint64_t str_ptr = stack_top - 16; /* leave 16-byte red-zone gap at top */

    /* Store argv strings */
    uint64_t argv_uva[64];  /* at most 64 args */
    if (argc > 63) argc = 63;
    for (int i = argc - 1; i >= 0; i--) {
        size_t len = 0;
        while (argv[i][len]) len++;
        len++;  /* include NUL */
        str_ptr -= (uint64_t)len;
        str_ptr &= ~0x0ULL;  /* no alignment needed for strings */
        write_str_uva(pml4, str_ptr, argv[i]);
        argv_uva[i] = str_ptr;
    }

    /* Store envp strings */
    uint64_t envp_uva[256];
    if (envc > 255) envc = 255;
    for (int i = envc - 1; i >= 0; i--) {
        size_t len = 0;
        while (envp[i][len]) len++;
        len++;
        str_ptr -= (uint64_t)len;
        write_str_uva(pml4, str_ptr, envp[i]);
        envp_uva[i] = str_ptr;
    }

    /* 16-byte random seed for AT_RANDOM */
    str_ptr -= 16;
    uint64_t at_random_uva = str_ptr;
    /* Write deterministic pseudo-random bytes */
    for (int i = 0; i < 16; i++) {
        uint8_t *kp = uva_to_kva(pml4, at_random_uva + (uint64_t)i);
        if (kp) *kp = (uint8_t)(0xAB ^ i);
    }

    /* Align stack pointer down to 16 bytes */
    str_ptr &= ~15ULL;

    /* --- Phase 2: build the stack frame --- */
    /* Layout (top=high, rsp=low):
     *   auxv[n], ..., auxv[0], AT_NULL(2 words)
     *   NULL
     *   envp[n-1], ..., envp[0]
     *   NULL
     *   argv[n-1], ..., argv[0]
     *   argc
     *   <rsp>
     */

    /* Count aux entries: we push 9 entries + AT_NULL */
    int n_aux = 9 + 1;  /* +1 for AT_NULL */
    /* Total words on stack:
     *   1 (argc) + (argc+1) (argv+NULL) + (envc+1) (envp+NULL) + n_aux*2 (auxv pairs) */
    int n_words = 1 + (argc + 1) + (envc + 1) + n_aux * 2;
    uint64_t rsp = str_ptr - (uint64_t)(n_words * 8);
    rsp &= ~15ULL;  /* 16-byte align */

    uint64_t cur = rsp;

    /* argc */
    write_u64_uva(pml4, cur, (uint64_t)argc); cur += 8;

    /* argv pointers */
    for (int i = 0; i < argc; i++) {
        write_u64_uva(pml4, cur, argv_uva[i]); cur += 8;
    }
    write_u64_uva(pml4, cur, 0); cur += 8;  /* NULL */

    /* envp pointers */
    for (int i = 0; i < envc; i++) {
        write_u64_uva(pml4, cur, envp_uva[i]); cur += 8;
    }
    write_u64_uva(pml4, cur, 0); cur += 8;  /* NULL */

    /* Auxiliary vector */
    #define AUX(t, v) do { \
        write_u64_uva(pml4, cur, (uint64_t)(t)); cur += 8; \
        write_u64_uva(pml4, cur, (uint64_t)(v)); cur += 8; \
    } while (0)

    AUX(AT_PHDR,   main_res->phdr_vaddr);
    AUX(AT_PHENT,  64);   /* sizeof(elf64_phdr_t) */
    AUX(AT_PHNUM,  main_res->phdr_count);
    AUX(AT_PAGESZ, 4096);
    AUX(AT_BASE,   interp_base);
    AUX(AT_FLAGS,  0);
    AUX(AT_ENTRY,  main_res->entry);
    AUX(AT_RANDOM, at_random_uva);
    AUX(AT_SECURE, 0);
    AUX(AT_NULL,   0);

    #undef AUX

    return rsp;
}
