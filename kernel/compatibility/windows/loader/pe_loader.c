/* kernel/compatibility/windows/loader/pe_loader.c — maps a PE32+ image into a new page map; every section must lie in user space (SEC-4). */
#include "pe_loader.h"
#include "pe.h"
#include "mm/virtual/user_memory.h"
#include "hal/platform/serial.h"
#include <stdint.h>
#include <stddef.h>

typedef struct pe_image {
    const uint8_t *data;
    size_t         size;
    uint64_t       image_base;
} pe_image_t;

static uint64_t page_up(uint64_t value) {
    return (value + VMM_PAGE_SIZE - 1) & ~(VMM_PAGE_SIZE - 1);
}

static const IMAGE_NT_HEADERS64 *nt_headers(const uint8_t *data, size_t size) {
    const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)data;
    if (size < sizeof(IMAGE_DOS_HEADER) || dos->e_magic != IMAGE_DOS_SIGNATURE) return NULL;
    if ((uint32_t)dos->e_lfanew + sizeof(IMAGE_NT_HEADERS64) > size) return NULL;
    const IMAGE_NT_HEADERS64 *headers = (const IMAGE_NT_HEADERS64 *)(data + dos->e_lfanew);
    if (headers->Signature != IMAGE_NT_SIGNATURE || headers->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64) return NULL;
    return headers->OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC ? headers : NULL;
}

static uint64_t section_flags(uint32_t characteristics) {
    uint64_t flags = VMM_USER;
    if (characteristics & IMAGE_SCN_MEM_WRITE) flags |= VMM_WRITABLE;
    if (!(characteristics & IMAGE_SCN_MEM_EXECUTE)) flags |= VMM_NX;
    return flags;
}

static int load_section(pagemap_t *pagemap, const pe_image_t *image, const IMAGE_SECTION_HEADER *section) {
    uint32_t virtual_size = section->VirtualSize, raw_size = section->SizeOfRawData;
    if (virtual_size == 0 && raw_size == 0) return 0;
    uint64_t start = image->image_base + section->VirtualAddress;
    uint64_t end = start + (virtual_size > raw_size ? virtual_size : raw_size);
    uint64_t page_start = start & ~(VMM_PAGE_SIZE - 1);
    if (end < start || !user_range_valid(page_start, page_up(end) - page_start)) return -1;
    vmm_page_range_t range = { page_start, (page_up(end) - page_start) / VMM_PAGE_SIZE,
                               section_flags(section->Characteristics), MEMORY_TAG };
    if (vmm_map_zeroed_pages(pagemap, &range) < 0) return -1;
    if (raw_size == 0 || section->PointerToRawData == 0) return 0;
    if ((uint64_t)section->PointerToRawData + raw_size > image->size) return -1;
    uint32_t copy_length = raw_size < virtual_size ? raw_size : virtual_size;
    return vmm_copy_to_pagemap(pagemap, start, image->data + section->PointerToRawData, copy_length);
}

int pe_load(const void *data, size_t size, pagemap_t *pagemap, uint64_t *entry) {
    const IMAGE_NT_HEADERS64 *headers = nt_headers(data, size);
    if (!headers) { serial_puts("[PE] Not a PE32+ AMD64 image.\n"); return -1; }
    pe_image_t image = { data, size, headers->OptionalHeader.ImageBase };
    const IMAGE_SECTION_HEADER *sections = (const IMAGE_SECTION_HEADER *)
        ((const uint8_t *)&headers->OptionalHeader + headers->FileHeader.SizeOfOptionalHeader);
    uint16_t section_count = headers->FileHeader.NumberOfSections;
    if ((const uint8_t *)(sections + section_count) > image.data + size) {
        serial_puts("[PE] Section table out of range.\n");
        return -1;
    }
    for (uint16_t index = 0; index < section_count; index++) {
        if (load_section(pagemap, &image, &sections[index]) < 0) {
            serial_puts("[PE] Section outside user space, out of memory, or data out of bounds.\n");
            return -1;
        }
    }
    *entry = image.image_base + headers->OptionalHeader.AddressOfEntryPoint;
    return 0;
}
