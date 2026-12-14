#include "address_space.h"
#include "../../kernel/lib/random.h"
#include "task.h"
#include "../../kernel/mm/pmm.h"
#include "../../kernel/mm/heap.h"
#include "../../kernel/vfs/page_cache.h"
#include "cpu/tlb.h"
#include <stddef.h>

#define PTE_COPY_ON_WRITE   (1ULL << 10)   /* available bit: private page shared read-only, a write copies it */
#define PTE_SOFTWARE_BITS   (VMM_OWNED_PAGE | PTE_COPY_ON_WRITE)
#define UNMAP_BATCH_PAGES   32

static slab_cache_t region_cache = SLAB_CACHE(memory_region_t);

static uint64_t page_down(uint64_t value) { return value & ~(USER_PAGE_SIZE - 1); }
static uint64_t page_up(uint64_t value)   { return (value + USER_PAGE_SIZE - 1) & ~(USER_PAGE_SIZE - 1); }

/* Other CPUs may run threads of this address space (docs/scheduler.md, "TLB shootdown"). */
static void flush_page(const address_space_t *space, uint64_t address) {
    tlb_shootdown_page((uint64_t)space->pagemap, address);
}

static void flush_all(const address_space_t *space) {
    tlb_shootdown_all((uint64_t)space->pagemap);
}

static uint64_t protection_to_pte_flags(uint32_t protection) {
    uint64_t flags = VMM_PRESENT;
    if (protection & (PROT_READ | PROT_WRITE | PROT_EXEC)) flags |= VMM_USER;
    if (protection & PROT_WRITE) flags |= VMM_WRITABLE;
    if (!(protection & PROT_EXEC)) flags |= VMM_NX;
    return flags;
}

/* Keeps copy-on-write pages read-only whatever the region allows. */
static uint64_t pte_with_protection(uint64_t pte, uint32_t protection) {
    uint64_t flags = protection_to_pte_flags(protection);
    if (pte & PTE_COPY_ON_WRITE) flags &= ~VMM_WRITABLE;
    return (pte & (VMM_ADDRESS_MASK | PTE_SOFTWARE_BITS | VMM_DIRTY)) | flags;
}

static void *new_page(uint64_t *physical_out) {
    uint64_t physical = (uint64_t)(uintptr_t)page_allocate_reclaiming(MEMORY_TAG);
    if (!physical) return NULL;
    *physical_out = physical;
    return phys_to_virt(physical);
}

static void *zeroed_page(uint64_t *physical_out) {
    void *page = new_page(physical_out);
    if (page) memory_set(page, 0, USER_PAGE_SIZE);
    return page;
}

/* ── Region list ─────────────────────────────────────────────────────── */

address_space_t *address_space_create(pagemap_t *pagemap) {
    address_space_t *space = kmalloc(sizeof(address_space_t));
    if (!space) return NULL;
    memory_set(space, 0, sizeof(address_space_t));
    space->reference_count = 1;
    space->pagemap = pagemap;
    address_space_choose_layout(space, 0);
    return space;
}

/* Linux x86-64: 28 bits of pages for mmap and PIE (arch_mmap_rnd), 22 bits for the stack (STACK_RND_MASK), 1 GiB for brk. */
void address_space_choose_layout(address_space_t *space, int randomize) {
    address_space_layout_t *layout = &space->layout;
    layout->executable_base = USER_EXECUTABLE_BASE;
    layout->mmap_top        = USER_MMAP_TOP;
    layout->stack_top       = USER_STACK_TOP;
    layout->stack_gap       = 0;
    layout->brk_gap         = 0;
    if (!randomize) return;
    layout->executable_base += (random_u64() & LAYOUT_MMAP_RANDOM_MASK) * USER_PAGE_SIZE;
    layout->mmap_top        -= (random_u64() & LAYOUT_MMAP_RANDOM_MASK) * USER_PAGE_SIZE;
    layout->stack_top       -= (random_u64() & LAYOUT_STACK_RANDOM_MASK) * USER_PAGE_SIZE;
    layout->stack_gap        = (random_u64() % LAYOUT_STACK_GAP_LIMIT) & ~15ULL;
    layout->brk_gap          = (random_u64() & LAYOUT_BRK_RANDOM_MASK) * USER_PAGE_SIZE;
}

memory_region_t *address_space_find(address_space_t *space, uint64_t address) {
    for (memory_region_t *region = space->regions; region; region = region->next) {
        if (address < region->start) return NULL;
        if (address < region->end) return region;
    }
    return NULL;
}

static void region_insert(address_space_t *space, memory_region_t *region) {
    memory_region_t **link = &space->regions;
    while (*link && (*link)->start < region->start) link = &(*link)->next;
    region->next = *link;
    *link = region;
}

static memory_region_t *region_duplicate(const memory_region_t *source) {
    memory_region_t *copy = slab_allocate(&region_cache);
    if (!copy) return NULL;
    *copy = *source;
    copy->next = NULL;
    if (copy->vnode) vnode_retain(copy->vnode);
    return copy;
}

/* Splits region at address (inside it); the upper half follows it in the list. */
static int region_split(memory_region_t *region, uint64_t address) {
    memory_region_t *upper = region_duplicate(region);
    if (!upper) return -ENOMEM;
    uint64_t delta = address - region->start;
    upper->start = address;
    upper->file_offset += delta;
    upper->file_bytes   = region->file_bytes > delta ? region->file_bytes - delta : 0;
    region->end  = address;
    upper->next  = region->next;
    region->next = upper;
    return 0;
}

static void region_free(memory_region_t *region) {
    vnode_release(region->vnode);
    kfree(region);
}

/* Shared mappings of disk files: their written pages go back to the file (docs/filesystems.md#durability). */
static int region_writes_back(const memory_region_t *region) {
    return region->kind == REGION_FILE_SHARED && region->vnode->ops->page == page_cache_shared_page;
}

/* Hands the CPU's dirty bit of a shared file page to the page cache, which writes the page back later. */
static void dirty_bit_transfer(const memory_region_t *region, uint64_t *pte, uint64_t address) {
    if (!(__atomic_fetch_and(pte, ~VMM_DIRTY, __ATOMIC_ACQ_REL) & VMM_DIRTY)) return;
    page_cache_mark_dirty(region->vnode, (region->file_offset + address - region->start) / USER_PAGE_SIZE);
}

/* Cleared PTEs whose pages are freed only after the TLB flush, like Linux mmu_gather: another CPU may still use them. */
typedef struct {
    const address_space_t *space;
    uint64_t addresses[UNMAP_BATCH_PAGES];
    uint64_t owned_pages[UNMAP_BATCH_PAGES];   /* 0: the page is not the mapping's own */
    uint32_t count;
} unmap_batch_t;

/* Up to the batch size one shootdown per page, a full batch one flush of the whole address space (Linux's ceiling is 33). */
static void unmap_batch_flush(unmap_batch_t *batch) {
    if (batch->count == UNMAP_BATCH_PAGES) flush_all(batch->space);
    else for (uint32_t index = 0; index < batch->count; index++) flush_page(batch->space, batch->addresses[index]);
    for (uint32_t index = 0; index < batch->count; index++)
        if (batch->owned_pages[index]) pmm_free((void *)batch->owned_pages[index]);
    batch->count = 0;
}

static void unmap_region(address_space_t *space, const memory_region_t *region) {
    int writes_back = region_writes_back(region);
    unmap_batch_t batch = { .space = space };
    for (uint64_t address = region->start; address < region->end; address += USER_PAGE_SIZE) {
        uint64_t *pte = vmm_get_pte(space->pagemap, address, 0);
        if (!pte || !(*pte & VMM_PRESENT)) continue;
        if (writes_back) dirty_bit_transfer(region, pte, address);
        batch.addresses[batch.count] = address;
        batch.owned_pages[batch.count] = (*pte & VMM_OWNED_PAGE) ? *pte & VMM_ADDRESS_MASK : 0;
        batch.count++;
        *pte = 0;
        if (batch.count == UNMAP_BATCH_PAGES) unmap_batch_flush(&batch);
    }
    unmap_batch_flush(&batch);
}

int address_space_unmap(address_space_t *space, uint64_t start, uint64_t length) {
    if (start & (USER_PAGE_SIZE - 1)) return -EINVAL;
    uint64_t end = page_up(start + length);
    if (end <= start || end > USER_SPACE_END) return -EINVAL;
    memory_region_t **link = &space->regions, *removed = NULL;
    int result = 0;
    while (*link) {
        memory_region_t *region = *link;
        if (region->end <= start) { link = &region->next; continue; }
        if (region->start >= end) break;
        if (region->start < start) {
            if (region_split(region, start) < 0) { result = -ENOMEM; break; }
            link = &region->next;
            continue;
        }
        if (region->end > end && region_split(region, end) < 0) { result = -ENOMEM; break; }
        unmap_region(space, region);
        *link = region->next;
        region->next = removed;
        removed = region;
    }
    while (removed) {   /* after the walk: dropping the last vnode reference may sleep */
        memory_region_t *next = removed->next;
        region_free(removed);
        removed = next;
    }
    return result;
}

/* msync: the dirty bits of shared file pages go to the page cache; synchronous also writes those files back. */
int address_space_sync(address_space_t *space, uint64_t start, uint64_t end, int synchronous) {
    int result = 0;
    uint64_t covered = start;
    for (memory_region_t *region = space->regions; region && region->start < end; region = region->next) {
        if (region->end <= start) continue;
        if (region->start > covered) result = -ENOMEM;
        covered = region->end;
        if (!region_writes_back(region)) continue;
        for (uint64_t address = region->start > start ? region->start : start; address < region->end && address < end;
             address += USER_PAGE_SIZE) {
            uint64_t *pte = vmm_get_pte(space->pagemap, address, 0);
            if (pte && (*pte & VMM_PRESENT) && (*pte & VMM_DIRTY)) {
                dirty_bit_transfer(region, pte, address);
                flush_page(space, address);
            }
        }
    }
    if (covered < end) result = -ENOMEM;
    for (uint64_t cursor = start; synchronous && cursor < end; ) {   /* the region list may change while a sync sleeps */
        memory_region_t *region = space->regions;
        while (region && (region->end <= cursor || !region_writes_back(region)) && region->start < end) region = region->next;
        if (!region || region->start >= end) break;
        vnode_t *vnode = region->vnode;
        cursor = region->end;
        vnode_retain(vnode);
        int sync_result = vfs_sync(vnode);
        vnode_release(vnode);
        if (sync_result < 0 && result == 0) result = sync_result;
    }
    return result;
}

static int range_is_free(address_space_t *space, uint64_t start, uint64_t end) {
    for (memory_region_t *region = space->regions; region; region = region->next)
        if (region->start < end && region->end > start) return 0;
    return 1;
}

/* Highest free gap below the layout's mmap top that fits length (top-down like Linux). */
static uint64_t find_free_range(address_space_t *space, uint64_t length) {
    uint64_t best = 0, gap_start = USER_MMAP_BOTTOM, top = space->layout.mmap_top;
    for (memory_region_t *region = space->regions; ; region = region->next) {
        uint64_t gap_end = region ? region->start : top;
        if (gap_end > top) gap_end = top;
        if (gap_end > gap_start && gap_end - gap_start >= length) best = gap_end - length;
        if (!region || region->start >= top) break;
        if (region->end > gap_start) gap_start = region->end;
    }
    return best;
}

int64_t address_space_map(address_space_t *space, const region_request_t *request) {
    uint64_t length = page_up(request->length);
    if (!length) return -EINVAL;
    uint64_t start = page_down(request->address);
    if (request->fixed) {
        if (start != request->address) return -EINVAL;
        if (start + length > USER_SPACE_END || start + length < start) return -ENOMEM;
        if (start < USER_MMAP_MINIMUM_ADDRESS) return -EPERM;
        if (!range_is_free(space, start, start + length)) {
            if (request->no_replace) return -EEXIST;
            int result = address_space_unmap(space, start, length);
            if (result < 0) return result;
        }
    } else if (start < USER_MMAP_MINIMUM_ADDRESS || start + length > USER_SPACE_END || start + length < start ||
               !range_is_free(space, start, start + length)) {
        start = find_free_range(space, length);
        if (!start) return -ENOMEM;
    }
    memory_region_t *region = slab_allocate(&region_cache);
    if (!region) return -ENOMEM;
    memory_set(region, 0, sizeof(memory_region_t));
    region->start           = start;
    region->end             = start + length;
    region->protection      = request->protection;
    region->kind            = request->kind;
    region->vnode           = request->vnode;
    region->file_offset     = request->file_offset;
    region->file_bytes      = request->file_bytes;
    region->device_physical = request->device_physical;
    region->grows_down      = request->grows_down;
    if (region->vnode) vnode_retain(region->vnode);
    region_insert(space, region);
    return (int64_t)start;
}

int address_space_protect(address_space_t *space, uint64_t start, uint64_t length, uint32_t protection) {
    if (start & (USER_PAGE_SIZE - 1)) return -EINVAL;
    uint64_t end = page_up(start + length);
    for (uint64_t address = start; address < end; ) {
        memory_region_t *region = address_space_find(space, address);
        if (!region) return -ENOMEM;
        address = region->end;
    }
    for (memory_region_t *region = space->regions; region && region->start < end; region = region->next) {
        if (region->end <= start) continue;
        if (region->start < start) { if (region_split(region, start) < 0) return -ENOMEM; continue; }
        if (region->end > end && region_split(region, end) < 0) return -ENOMEM;
        region->protection = protection;
        for (uint64_t address = region->start; address < region->end; address += USER_PAGE_SIZE) {
            uint64_t *pte = vmm_get_pte(space->pagemap, address, 0);
            if (!pte || !(*pte & VMM_PRESENT)) continue;
            *pte = pte_with_protection(*pte, protection);
            flush_page(space, address);
        }
    }
    return 0;
}

/* ── Demand paging ───────────────────────────────────────────────────── */

/* Page behind page_address and its PTE software bits; see docs/memory.md ("User memory"). */
static int region_fill_page(memory_region_t *region, uint64_t page_address, int write, uint64_t *physical_out,
                            uint64_t *software_bits) {
    uint64_t offset = page_address - region->start;
    vnode_ops_t *operations = region->vnode ? region->vnode->ops : NULL;
    *software_bits = VMM_OWNED_PAGE;
    if (region->kind == REGION_DEVICE) {
        *physical_out = region->device_physical + offset;
        if (!pmm_page_reference(*physical_out)) *software_bits = 0;
        return 0;
    }
    if (region->kind == REGION_FILE_SHARED && operations && operations->page) {
        uint64_t physical = operations->page(region->vnode, (region->file_offset + offset) / USER_PAGE_SIZE);
        if (!physical) return -ENOMEM;
        *physical_out = physical;
        return 0;
    }
    uint64_t file_position = region->file_offset + offset;
    if (region->kind == REGION_FILE_PRIVATE && !write && operations && operations->read_page &&
        offset + USER_PAGE_SIZE <= region->file_bytes && !(file_position & (USER_PAGE_SIZE - 1))) {
        uint64_t physical = operations->read_page(region->vnode, file_position / USER_PAGE_SIZE);
        if (physical) {
            *physical_out = physical;
            *software_bits = PTE_COPY_ON_WRITE | (pmm_page_references(physical) ? VMM_OWNED_PAGE : 0);
            return 0;
        }
    }
    uint8_t *page = zeroed_page(physical_out);
    if (!page) return -ENOMEM;
    if (region->kind != REGION_ANONYMOUS && offset < region->file_bytes) {
        uint64_t bytes = region->file_bytes - offset;
        if (bytes > USER_PAGE_SIZE) bytes = USER_PAGE_SIZE;
        vfs_read(region->vnode, page, region->file_offset + offset, bytes);
    }
    return 0;
}

static int map_region_page(address_space_t *space, memory_region_t *region, uint64_t page_address, int write) {
    uint64_t physical, software_bits;
    if (region_fill_page(region, page_address, write, &physical, &software_bits) < 0) return -ENOMEM;
    vmm_map_page(space->pagemap, page_address, physical, pte_with_protection(software_bits, region->protection));
    return 0;
}

/* Gives the space its own copy of a copy-on-write page, or just makes it writable when no one else holds it. */
static int copy_on_write_break(address_space_t *space, uint64_t *pte, uint64_t page_address, uint32_t protection) {
    uint64_t physical = *pte & VMM_ADDRESS_MASK;
    uint64_t released = 0;   /* the shared page's reference goes only after the flush, like unmap */
    if (!(*pte & VMM_OWNED_PAGE) || pmm_page_references(physical) > 1) {
        uint64_t copy;
        void *page = new_page(&copy);
        if (!page) return -ENOMEM;
        memory_copy(page, phys_to_virt(physical), USER_PAGE_SIZE);
        if (*pte & VMM_OWNED_PAGE) released = physical;
        physical = copy;
    }
    *pte = physical | VMM_OWNED_PAGE | protection_to_pte_flags(protection);
    flush_page(space, page_address);
    if (released) pmm_free((void *)released);
    return 0;
}

static memory_region_t *grow_stack_region(address_space_t *space, uint64_t address) {
    for (memory_region_t *region = space->regions; region; region = region->next) {
        if (region->start <= address) continue;
        if (!region->grows_down || region->end - page_down(address) > USER_STACK_SIZE) return NULL;
        region->start = page_down(address);
        return region;
    }
    return NULL;
}

int address_space_handle_fault(address_space_t *space, uint64_t address, int write, int instruction_fetch) {
    memory_region_t *region = address_space_find(space, address);
    if (!region) region = grow_stack_region(space, address);
    if (!region) return SEGV_MAPERR;
    uint32_t protection = region->protection;
    if (!(protection & (PROT_READ | PROT_WRITE | PROT_EXEC))) return SEGV_ACCERR;
    if (write && !(protection & PROT_WRITE)) return SEGV_ACCERR;
    if (instruction_fetch && !(protection & PROT_EXEC)) return SEGV_ACCERR;
    uint64_t page_address = page_down(address);
    uint64_t *pte = vmm_get_pte(space->pagemap, page_address, 0);
    if (pte && (*pte & VMM_PRESENT)) {
        if (write && (*pte & PTE_COPY_ON_WRITE))
            return copy_on_write_break(space, pte, page_address, protection) < 0 ? SEGV_MAPERR : 0;
        *pte = pte_with_protection(*pte, protection);
        flush_page(space, page_address);
        return 0;
    }
    return map_region_page(space, region, page_address, write) < 0 ? SEGV_MAPERR : 0;
}

int address_space_write(address_space_t *space, uint64_t address, const void *data, uint64_t length) {
    const uint8_t *source = data;
    while (length) {
        uint64_t page_address = page_down(address);
        uint64_t *pte = vmm_get_pte(space->pagemap, page_address, 0);
        if (!pte || !(*pte & VMM_PRESENT) || (*pte & PTE_COPY_ON_WRITE)) {
            memory_region_t *region = address_space_find(space, address);
            if (!region) return -EFAULT;
            int result = pte && (*pte & VMM_PRESENT) ? copy_on_write_break(space, pte, page_address, region->protection)
                                                     : map_region_page(space, region, page_address, 1);
            if (result < 0) return -EFAULT;
            pte = vmm_get_pte(space->pagemap, page_address, 0);
        }
        uint64_t in_page = address - page_address;
        uint64_t chunk = USER_PAGE_SIZE - in_page;
        if (chunk > length) chunk = length;
        memory_copy((uint8_t *)phys_to_virt(*pte & VMM_ADDRESS_MASK) + in_page, source, chunk);
        source += chunk; address += chunk; length -= chunk;
    }
    return 0;
}

/* ── fork and teardown ───────────────────────────────────────────────── */

address_space_t *address_space_clone(address_space_t *source, pagemap_t *target_pagemap) {
    address_space_t *copy = address_space_create(target_pagemap);
    if (!copy) return NULL;
    copy->brk_start = source->brk_start;
    copy->brk_end   = source->brk_end;
    copy->layout    = source->layout;
    memory_region_t **tail = &copy->regions;
    for (memory_region_t *region = source->regions; region; region = region->next) {
        memory_region_t *duplicate = region_duplicate(region);
        if (!duplicate) { address_space_release(copy); return NULL; }
        *tail = duplicate;
        tail = &duplicate->next;
        for (uint64_t address = region->start; address < region->end; address += USER_PAGE_SIZE) {
            uint64_t *pte = vmm_get_pte(source->pagemap, address, 0);
            if (!pte || !(*pte & VMM_PRESENT)) continue;
            uint64_t physical = *pte & VMM_ADDRESS_MASK;
            if (*pte & VMM_OWNED_PAGE) pmm_page_reference(physical);
            if (region->kind == REGION_ANONYMOUS || region->kind == REGION_FILE_PRIVATE)
                *pte = (*pte | PTE_COPY_ON_WRITE) & ~VMM_WRITABLE;
            vmm_map_page(target_pagemap, address, physical, *pte & ~VMM_ADDRESS_MASK);
        }
    }
    flush_all(source);
    return copy;
}

void address_space_release(address_space_t *space) {
    if (--space->reference_count > 0) return;
    while (space->regions) {
        memory_region_t *region = space->regions;
        space->regions = region->next;
        unmap_region(space, region);
        region_free(region);
    }
    vmm_release_user_pagemap(space->pagemap);
    kfree(space);
}
