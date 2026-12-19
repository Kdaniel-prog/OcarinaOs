/* kernel/core/kexec/kexec.c — Linux kexec_core.c and machine_kexec_64.c for one normal image (see docs/kernel/crash-capture.md). */
#include "kexec.h"
#include "core/log/log.h"
#include "hal/bus/pci.h"
#include "hal/cpu/smp/smp.h"
#include "hal/cpu/spinlock.h"
#include "mm/heap/heap.h"
#include "mm/physical/pmm.h"
#include "mm/virtual/vmm.h"
#include "mm/virtual/user_memory.h"
#include "hal/platform/limine/limine_requests.h"
#include "hal/platform/serial.h"
#include "compatibility/linux/linux_uapi.h"
#include <stddef.h>

#define PAGE_SIZE              4096ULL
#define PAGE_ADDRESS_MASK      (~(PAGE_SIZE - 1))
#define ENTRIES_PER_PAGE       512
#define IND_DESTINATION        0x1ULL
#define IND_INDIRECTION        0x2ULL
#define IND_DONE               0x4ULL
#define IND_SOURCE             0x8ULL
#define IDENTITY_MINIMUM       0x100000000ULL           /* always map the first 4 GiB, like the firmware identity map */
#define GIGABYTE               0x40000000ULL
#define DESTINATION_LIMIT      ((1ULL << 46) - 1)       /* KEXEC_DESTINATION_MEMORY_LIMIT: MAXMEM - 1 with 4-level paging */
#define TABLE_FLAGS            (VMM_PRESENT | VMM_WRITABLE)

extern const uint8_t kexec_relocate_start[];
extern const uint8_t kexec_relocate_end[];

typedef void (*relocate_function_t)(uint64_t first_entry_page, uint64_t entry, uint64_t stack_top);

/* Every page here is outside every destination range, so the copy loop never overwrites what it still reads. */
typedef struct {
    uint64_t        entry;
    kexec_segment_t segments[KEXEC_SEGMENT_MAX];
    uint64_t        segment_count;
    uint64_t        first_entry_page;      /* physical; entries chain through IND_INDIRECTION */
    uint64_t       *entry_page;            /* page being filled (HHDM) */
    uint32_t        entry_index;
    uint64_t        control_page;          /* relocation code at the start, stack at the end */
    uint64_t        page_map;              /* PML4: identity map of the low half, kernel half shared */
    uint64_t       *table_pages;           /* PML4, PDPT and PD pages to free */
    uint64_t        table_page_count;
    uint64_t        rejected_pages;        /* destination pages the allocator offered: a list through the pages */
} kexec_image_t;

static kexec_image_t *loaded_image;
static uint32_t       kexec_busy;          /* kexec_trylock */

static int range_is_destination(const kexec_image_t *image, uint64_t start, uint64_t end) {
    for (uint64_t index = 0; index < image->segment_count; index++) {
        const kexec_segment_t *segment = &image->segments[index];
        if (end > segment->memory && start < segment->memory + segment->memory_size) return 1;
    }
    return 0;
}

/* Linux kimage_alloc_page: pages inside a destination are set aside until the load ends. */
static uint64_t safe_page_allocate(kexec_image_t *image) {
    for (;;) {
        uint64_t page = (uint64_t)(uintptr_t)pmm_alloc();
        if (!page) return 0;
        if (!range_is_destination(image, page, page + PAGE_SIZE)) return page;
        *(uint64_t *)phys_to_virt(page) = image->rejected_pages;
        image->rejected_pages = page;
    }
}

static void rejected_pages_free(kexec_image_t *image) {
    while (image->rejected_pages) {
        uint64_t page = image->rejected_pages;
        image->rejected_pages = *(uint64_t *)phys_to_virt(page);
        pmm_free((void *)(uintptr_t)page);
    }
}

static void page_zero(uint64_t page) {
    uint64_t *words = phys_to_virt(page);
    for (uint32_t index = 0; index < ENTRIES_PER_PAGE; index++) words[index] = 0;
}

/* kimage_add_entry; the slot after the last entry always holds IND_DONE, the last slot of a page is the link. */
static int entry_add(kexec_image_t *image, uint64_t value) {
    if (image->entry_index == ENTRIES_PER_PAGE - 1) {
        uint64_t page = safe_page_allocate(image);
        if (!page) return -ENOMEM;
        image->entry_page[image->entry_index] = page | IND_INDIRECTION;
        image->entry_page = phys_to_virt(page);
        image->entry_index = 0;
    }
    image->entry_page[image->entry_index++] = value;
    image->entry_page[image->entry_index] = IND_DONE;
    return 0;
}

static void entries_free(kexec_image_t *image) {
    uint64_t page = image->first_entry_page;
    for (uint32_t index = 0; page;) {
        uint64_t value = ((uint64_t *)phys_to_virt(page))[index++];
        if (value & IND_DONE) break;
        if (value & IND_INDIRECTION) { pmm_free((void *)(uintptr_t)page); page = value & PAGE_ADDRESS_MASK; index = 0; }
        else if (value & IND_SOURCE) pmm_free((void *)(uintptr_t)(value & PAGE_ADDRESS_MASK));
    }
    if (page) pmm_free((void *)(uintptr_t)page);
}

static void image_free(kexec_image_t *image) {
    if (!image) return;
    entries_free(image);
    for (uint64_t index = 0; index < image->table_page_count; index++) pmm_free((void *)(uintptr_t)image->table_pages[index]);
    kfree(image->table_pages);
    if (image->control_page) pmm_free((void *)(uintptr_t)image->control_page);
    rejected_pages_free(image);
    kfree(image);
}

/* sanity_check_segment_list: page alignment, the address limit, no overlap, data fits, at most half of RAM. */
static int segments_check(const kexec_segment_t *segments, uint64_t segment_count) {
    uint64_t total_pages = 0, usable_pages = pmm_total_pages();
    for (uint64_t index = 0; index < segment_count; index++) {
        uint64_t start = segments[index].memory, end = start + segments[index].memory_size;
        if (start > end || (start | end) & ~PAGE_ADDRESS_MASK || end >= DESTINATION_LIMIT) return -EADDRNOTAVAIL;
    }
    for (uint64_t index = 0; index < segment_count; index++) {
        uint64_t start = segments[index].memory, end = start + segments[index].memory_size;
        for (uint64_t other = 0; other < index; other++)
            if (end > segments[other].memory && start < segments[other].memory + segments[other].memory_size) return -EINVAL;
    }
    for (uint64_t index = 0; index < segment_count; index++)
        if (segments[index].buffer_size > segments[index].memory_size) return -EINVAL;
    for (uint64_t index = 0; index < segment_count; index++) {
        uint64_t pages = segments[index].memory_size / PAGE_SIZE;
        if (pages > usable_pages / 2) return -EINVAL;
        total_pages += pages;
    }
    return total_pages > usable_pages / 2 ? -EINVAL : 0;
}

/* kimage_load_normal_segment: source pages hold the user data, zero-filled up to memory_size. */
static int segment_load(kexec_image_t *image, const kexec_segment_t *segment) {
    int result = entry_add(image, segment->memory | IND_DESTINATION);
    for (uint64_t offset = 0; result == 0 && offset < segment->memory_size; offset += PAGE_SIZE) {
        uint64_t page = safe_page_allocate(image);
        if (!page) return -ENOMEM;
        page_zero(page);
        uint64_t length = offset < segment->buffer_size ? segment->buffer_size - offset : 0;
        if (length > PAGE_SIZE) length = PAGE_SIZE;
        if (length && copy_from_user(phys_to_virt(page), segment->buffer + offset, length) < 0) {
            pmm_free((void *)(uintptr_t)page);
            return -EFAULT;
        }
        result = entry_add(image, page | IND_SOURCE);
        if (result < 0) pmm_free((void *)(uintptr_t)page);
    }
    return result;
}

static uint64_t identity_limit(const kexec_image_t *image) {
    uint64_t limit = IDENTITY_MINIMUM;
    struct limine_memmap_response *memmap = limine_memmap_request.response;
    for (uint64_t index = 0; memmap && index < memmap->entry_count; index++) {
        uint64_t end = memmap->entries[index]->base + memmap->entries[index]->length;
        if (end > limit) limit = end;
    }
    for (uint64_t index = 0; index < image->segment_count; index++) {
        uint64_t end = image->segments[index].memory + image->segments[index].memory_size;
        if (end > limit) limit = end;
    }
    return (limit + GIGABYTE - 1) & ~(GIGABYTE - 1);
}

static uint64_t *table_child(kexec_image_t *image, uint64_t *table, uint64_t index) {
    if (!(table[index] & VMM_PRESENT)) {
        uint64_t page = safe_page_allocate(image);
        if (!page) return NULL;
        page_zero(page);
        image->table_pages[image->table_page_count++] = page;
        table[index] = page | TABLE_FLAGS;
    }
    return phys_to_virt(table[index] & VMM_ADDRESS_MASK);
}

/* init_pgtable: 2 MiB identity pages over RAM and every destination; kexec_reboot adds the kernel half. */
static int page_map_build(kexec_image_t *image) {
    uint64_t limit = identity_limit(image);
    uint64_t gigabytes = limit / GIGABYTE;
    image->table_pages = kmalloc((1 + gigabytes / ENTRIES_PER_PAGE + 1 + gigabytes) * sizeof(uint64_t));
    uint64_t pml4_page = image->table_pages ? safe_page_allocate(image) : 0;
    if (!pml4_page) return -ENOMEM;
    image->table_pages[image->table_page_count++] = pml4_page;
    page_zero(pml4_page);
    uint64_t *pml4 = phys_to_virt(pml4_page);
    for (uint64_t address = 0; address < limit; address += VMM_LARGE_PAGE_SIZE) {
        uint64_t *pdpt = table_child(image, pml4, (address >> 39) & (ENTRIES_PER_PAGE - 1));
        uint64_t *pd = pdpt ? table_child(image, pdpt, (address >> 30) & (ENTRIES_PER_PAGE - 1)) : NULL;
        if (!pd) return -ENOMEM;
        pd[(address >> 21) & (ENTRIES_PER_PAGE - 1)] = address | TABLE_FLAGS | VMM_HUGE;
    }
    image->page_map = pml4_page;
    return 0;
}

static int control_page_build(kexec_image_t *image) {
    image->control_page = safe_page_allocate(image);
    if (!image->control_page) return -ENOMEM;
    uint8_t *code = phys_to_virt(image->control_page);
    uintptr_t code_size = (uintptr_t)kexec_relocate_end - (uintptr_t)kexec_relocate_start;
    for (uintptr_t offset = 0; offset < code_size; offset++) code[offset] = kexec_relocate_start[offset];
    return 0;
}

static int image_build(kexec_image_t *image, uint64_t entry, const kexec_segment_t *segments, uint64_t segment_count) {
    image->entry = entry;
    image->segment_count = segment_count;
    for (uint64_t index = 0; index < segment_count; index++) image->segments[index] = segments[index];
    int result = segments_check(segments, segment_count);
    if (result < 0) return result;
    image->first_entry_page = safe_page_allocate(image);
    if (!image->first_entry_page) return -ENOMEM;
    image->entry_page = phys_to_virt(image->first_entry_page);
    image->entry_page[0] = IND_DONE;
    for (uint64_t index = 0; result == 0 && index < segment_count; index++) result = segment_load(image, &segments[index]);
    if (result == 0) result = control_page_build(image);
    if (result == 0) result = page_map_build(image);
    rejected_pages_free(image);
    return result;
}

int kexec_image_load(uint64_t entry, const kexec_segment_t *segments, uint64_t segment_count) {
    if (__atomic_exchange_n(&kexec_busy, 1, __ATOMIC_ACQUIRE)) return -EBUSY;
    int result = 0;
    kexec_image_t *image = NULL;
    if (segment_count) {
        image = kmalloc(sizeof(kexec_image_t));
        if (!image) result = -ENOMEM;
        else *image = (kexec_image_t){ 0 };
        if (image) result = image_build(image, entry, segments, segment_count);
    }
    if (result == 0) { kexec_image_t *previous = loaded_image; loaded_image = image; image = previous; }
    image_free(image);
    __atomic_store_n(&kexec_busy, 0, __ATOMIC_RELEASE);
    return result;
}

/* Linux kexec_trylock in reboot(2): kept for good, so no kexec_load can swap or free the image any more. */
int kexec_reboot_claim(void) {
    if (__atomic_exchange_n(&kexec_busy, 1, __ATOMIC_ACQUIRE)) return -EBUSY;
    if (loaded_image) return 0;
    __atomic_store_n(&kexec_busy, 0, __ATOMIC_RELEASE);
    return -EINVAL;
}

/* machine_shutdown + machine_kexec: other CPUs parked, bus mastering off, then relocate_kernel from the control page. */
void kexec_reboot(void) {
    kexec_image_t *image = loaded_image;
    interrupts_save_and_disable();
    smp_stop_other_cpus();
    serial_puts("kexec_core: Starting new kernel\n");   // after the stop: no other CPU's output splits the line
    log_panic_flush();
    pci_disable_bus_mastering_all();
    uint64_t *pml4 = phys_to_virt(image->page_map);
    const uint64_t *kernel_pml4 = phys_to_virt((uint64_t)kernel_pagemap);
    for (uint32_t index = VMM_HIGHER_HALF_FIRST_ENTRY; index < ENTRIES_PER_PAGE; index++) pml4[index] = kernel_pml4[index];
    vmm_switch_pagemap((pagemap_t *)image->page_map);
    relocate_function_t relocate = (relocate_function_t)(uintptr_t)image->control_page;
    relocate(image->first_entry_page, image->entry, image->control_page + PAGE_SIZE);
    __builtin_unreachable();
}
