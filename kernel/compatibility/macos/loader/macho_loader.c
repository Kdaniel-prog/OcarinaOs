/* kernel/compatibility/macos/loader/macho_loader.c — maps a Mach-O 64-bit executable into a new page map; segments must lie in user space (SEC-4). */
#include "macho_loader.h"
#include "macho.h"
#include "mm/virtual/user_memory.h"
#include "hal/platform/serial.h"
#include <stddef.h>

typedef struct macho_load_state {
    const uint8_t *data;
    size_t         size;
    pagemap_t     *pagemap;
    uint64_t       thread_entry;  /* LC_UNIXTHREAD: RIP */
    uint64_t       main_offset;   /* LC_MAIN: offset from the lowest mapped segment */
    int            has_main;
    uint64_t       load_base;     /* lowest mapped vmaddr */
} macho_load_state_t;

static uint64_t page_up(uint64_t value) {
    return (value + VMM_PAGE_SIZE - 1) & ~(VMM_PAGE_SIZE - 1);
}

static uint64_t segment_flags(int32_t protection) {
    uint64_t flags = VMM_USER | VMM_NX;
    if (protection & VM_PROT_WRITE) flags |= VMM_WRITABLE;
    if (protection & VM_PROT_EXECUTE) flags &= ~VMM_NX;
    return flags;
}

/* Segments without file data (__PAGEZERO) are skipped. */
static int load_segment(macho_load_state_t *state, const segment_command_64_t *segment) {
    if (segment->vmsize == 0 || segment->filesize == 0) return 0;
    uint64_t page_start = segment->vmaddr & ~(VMM_PAGE_SIZE - 1);
    uint64_t end = segment->vmaddr + segment->vmsize;
    if (end < segment->vmaddr || !user_range_valid(page_start, page_up(end) - page_start)) return -1;
    if (segment->fileoff > state->size || segment->filesize > state->size - segment->fileoff) return -1;
    vmm_page_range_t range = { page_start, (page_up(end) - page_start) / VMM_PAGE_SIZE,
                               segment_flags(segment->initprot), MEMORY_TAG };
    if (vmm_map_zeroed_pages(state->pagemap, &range) < 0) return -1;
    if (segment->vmaddr < state->load_base) state->load_base = segment->vmaddr;
    uint64_t copy_length = segment->filesize < segment->vmsize ? segment->filesize : segment->vmsize;
    return vmm_copy_to_pagemap(state->pagemap, segment->vmaddr, state->data + segment->fileoff, copy_length);
}

static int load_command(macho_load_state_t *state, const load_command_t *command) {
    if (command->cmd == LC_SEGMENT_64 && command->cmdsize >= sizeof(segment_command_64_t))
        return load_segment(state, (const segment_command_64_t *)command);
    if (command->cmd == LC_UNIXTHREAD && command->cmdsize >= sizeof(thread_command_t))
        state->thread_entry = ((const thread_command_t *)command)->rip;
    if (command->cmd == LC_MAIN && command->cmdsize >= sizeof(entry_point_command_t)) {
        state->main_offset = ((const entry_point_command_t *)command)->entryoff;
        state->has_main = 1;
    }
    return 0;
}

static int header_valid(const void *data, size_t size) {
    const mach_header_64_t *header = data;
    return size >= sizeof(mach_header_64_t) && header->magic == MH_MAGIC_64 &&
           header->cputype == CPU_TYPE_X86_64 && header->filetype == MH_EXECUTE;
}

int macho_load(const void *data, size_t size, pagemap_t *pagemap, uint64_t *entry) {
    if (!header_valid(data, size)) { serial_puts("[MACHO] Not an x86_64 Mach-O executable.\n"); return -1; }
    macho_load_state_t state = { .data = data, .size = size, .pagemap = pagemap, .load_base = UINT64_MAX };
    uint64_t offset = sizeof(mach_header_64_t);
    for (uint32_t index = 0; index < ((const mach_header_64_t *)data)->ncmds; index++) {
        const load_command_t *command = (const load_command_t *)(state.data + offset);
        if (offset + sizeof(load_command_t) > size || command->cmdsize < sizeof(load_command_t) ||
            command->cmdsize > size - offset || load_command(&state, command) < 0) {
            serial_puts("[MACHO] Bad load command or segment outside user space.\n");
            return -1;
        }
        offset += command->cmdsize;
    }
    if (state.load_base == UINT64_MAX) { serial_puts("[MACHO] No loadable segment.\n"); return -1; }
    *entry = state.has_main ? state.load_base + state.main_offset : state.thread_entry;
    return 0;
}
