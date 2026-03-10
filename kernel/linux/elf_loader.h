#pragma once
#include <stdint.h>
#include <stddef.h>
#include "../../kernel/mm/vmm.h"

// Result filled by elf_load() on success
typedef struct {
    uint64_t entry;        // virtual entry point (adjusted for PIE load base)
    uint64_t load_base;    // actual load base (0 for ET_EXEC, random for ET_DYN – stub: 0)
    uint64_t phdr_vaddr;   // virtual address of the program header table (for auxv AT_PHDR)
    uint16_t phdr_count;   // number of program headers (for auxv AT_PHNUM)
    uint64_t brk_start;    // first virtual address past all loaded segments (heap base)
} elf_load_result_t;

// Load an ELF64 binary from a memory buffer into a user pagemap.
// elf_data  – pointer to the raw ELF bytes (kernel-accessible)
// elf_size  – byte count of the buffer
// pml4      – target user pagemap
// out       – filled on success
// Returns 0 on success, negative error code on failure.
int elf_load(const void *elf_data, size_t elf_size,
             pagemap_t *pml4, elf_load_result_t *out);
