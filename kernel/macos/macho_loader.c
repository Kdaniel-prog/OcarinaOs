#include "macho_loader.h"
#include "macho.h"
#include "mm/pmm.h"
#include "mm/vmm.h"
#include "platform/serial.h"
#include <stddef.h>

/* Walk the HHDM PML4 to copy file bytes into a user pagemap page.
   Identical pattern to elf_loader.c.                                */
static void copy_to_user(pagemap_t *pm, uint64_t vaddr,
                          const uint8_t *src, uint64_t len) {
    while (len > 0) {
        uint64_t page_va   = vaddr & ~0xFFFULL;
        uint64_t page_off  = vaddr &  0xFFFULL;
        uint64_t chunk     = 4096 - page_off;
        if (chunk > len) chunk = len;

        /* Walk PML4 → ... → PTE to find physical address */
        uint64_t *pml4 = (uint64_t *)phys_to_virt((uint64_t)pm);
        uint64_t  idx4 = (page_va >> 39) & 0x1FF;
        uint64_t  idx3 = (page_va >> 30) & 0x1FF;
        uint64_t  idx2 = (page_va >> 21) & 0x1FF;
        uint64_t  idx1 = (page_va >> 12) & 0x1FF;

        if (!(pml4[idx4] & 1)) goto next;
        uint64_t *pdpt = (uint64_t *)phys_to_virt(pml4[idx4] & 0x000FFFFFFFFFF000ULL);
        if (!(pdpt[idx3] & 1)) goto next;
        uint64_t *pd   = (uint64_t *)phys_to_virt(pdpt[idx3] & 0x000FFFFFFFFFF000ULL);
        if (!(pd[idx2]  & 1)) goto next;
        uint64_t *pt   = (uint64_t *)phys_to_virt(pd[idx2]   & 0x000FFFFFFFFFF000ULL);
        if (!(pt[idx1]  & 1)) goto next;

        uint8_t *dst = (uint8_t *)phys_to_virt(pt[idx1] & 0x000FFFFFFFFFF000ULL);
        dst += page_off;
        for (uint64_t i = 0; i < chunk; i++) dst[i] = src[i];

next:
        src   += chunk;
        vaddr += chunk;
        len   -= chunk;
    }
}

int macho_load(const void *data, size_t size,
               pagemap_t *pagemap, macho_load_result_t *out) {
    if (size < sizeof(mach_header_64_t)) return -1;

    const mach_header_64_t *hdr = (const mach_header_64_t *)data;

    if (hdr->magic != MH_MAGIC_64) {
        serial_puts("[MACHO] Bad magic.\n");
        return -1;
    }
    if (hdr->cputype != CPU_TYPE_X86_64) {
        serial_puts("[MACHO] Not x86_64.\n");
        return -1;
    }
    if (hdr->filetype != MH_EXECUTE) {
        serial_puts("[MACHO] Not an executable.\n");
        return -1;
    }

    const uint8_t *base  = (const uint8_t *)data;
    const uint8_t *lcptr = base + sizeof(mach_header_64_t);
    uint64_t       entry = 0;
    uint64_t       load_base = UINT64_MAX;

    for (uint32_t i = 0; i < hdr->ncmds; i++) {
        const load_command_t *lc = (const load_command_t *)lcptr;

        if (lc->cmd == LC_SEGMENT_64) {
            const segment_command_64_t *seg = (const segment_command_64_t *)lcptr;

            /* Skip __PAGEZERO and empty segments */
            if (seg->vmsize == 0 || seg->filesize == 0) goto next_lc;

            uint64_t vmm_flags = VMM_USER | VMM_NX;
            if (seg->initprot & VM_PROT_WRITE)   vmm_flags |= VMM_WRITABLE;
            if (seg->initprot & VM_PROT_EXECUTE)  vmm_flags &= ~VMM_NX;

            uint64_t num_pages = (seg->vmsize + 0xFFF) >> 12;
            for (uint64_t p = 0; p < num_pages; p++) {
                void *phys = pmm_alloc();
                if (!phys) { serial_puts("[MACHO] OOM.\n"); return -1; }
                uint64_t virt = seg->vmaddr + p * 4096;
                vmm_map_page(pagemap, virt, (uint64_t)phys, vmm_flags);
                /* Zero the page via HHDM */
                uint64_t *kv = phys_to_virt((uint64_t)phys);
                for (int j = 0; j < 512; j++) kv[j] = 0;
            }

            /* Copy file data into the mapped pages */
            if (seg->fileoff + seg->filesize <= size) {
                copy_to_user(pagemap, seg->vmaddr,
                             base + seg->fileoff, seg->filesize);
            }

            if (seg->vmaddr < load_base) load_base = seg->vmaddr;
        }
        else if (lc->cmd == LC_UNIXTHREAD) {
            const thread_command_t *tc = (const thread_command_t *)lcptr;
            entry = tc->rip;
        }
        else if (lc->cmd == LC_MAIN) {
            const entry_point_command_t *ep = (const entry_point_command_t *)lcptr;
            /* LC_MAIN gives file offset; actual VA = load_base + entryoff */
            /* We resolve after all segments are processed */
            entry = ep->entryoff;   /* temporary — fixup below */
            (void)ep;
        }

next_lc:
        lcptr += lc->cmdsize;
    }

    /* If entry came from LC_MAIN it is a file offset, not a VA.
       Convert using load_base (first mapped segment).               */
    if (entry < 0x1000 && load_base != UINT64_MAX)
        entry += load_base;

    if (load_base == UINT64_MAX) { serial_puts("[MACHO] No loadable segment.\n"); return -1; }
    if (!entry)                  { serial_puts("[MACHO] No entry point.\n");      return -1; }

    out->entry     = entry;
    out->load_base = load_base;

    serial_puts("[MACHO] Loaded: entry=0x");
    /* print hex via serial */
    static const char h[] = "0123456789ABCDEF";
    char buf[17]; buf[16] = '\0';
    uint64_t v = entry;
    for (int i = 15; i >= 0; i--) { buf[i] = h[v & 0xF]; v >>= 4; }
    serial_puts(buf);
    serial_puts(" base=0x");
    v = load_base;
    for (int i = 15; i >= 0; i--) { buf[i] = h[v & 0xF]; v >>= 4; }
    serial_puts(buf);
    serial_puts("\n");

    return 0;
}
