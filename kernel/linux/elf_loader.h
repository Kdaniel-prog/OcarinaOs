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
    char     interp[256];  // PT_INTERP path (empty string if static binary)
} elf_load_result_t;

// Load an ELF64 binary from a memory buffer into a user pagemap.
// elf_data  – pointer to the raw ELF bytes (kernel-accessible)
// elf_size  – byte count of the buffer
// pml4      – target user pagemap
// out       – filled on success
// Returns 0 on success, negative error code on failure.
int elf_load(const void *elf_data, size_t elf_size,
             pagemap_t *pml4, elf_load_result_t *out);

// Like elf_load but loads ET_DYN (PIE/shared-object) at explicit_base.
// For ET_EXEC, explicit_base is ignored (absolute addresses always used).
// Use this to load ld-linux.so.2 at a known high address (e.g. 0x7FD000000000).
int elf_load_at(const void *elf_data, size_t elf_size,
                pagemap_t *pml4, uint64_t explicit_base,
                elf_load_result_t *out);

/*
 * elf_setup_stack — build the Linux startup stack in a user pagemap.
 *
 * Writes argc, argv[], envp[], and the auxiliary vector onto the pages
 * already mapped at stack_top - USER_STACK_PAGES*4096 .. stack_top.
 *
 * Parameters:
 *   pml4       – user pagemap (must already have stack pages mapped)
 *   stack_top  – the virtual top of the stack (first page = stack_top - 4096*n)
 *   argv       – NULL-terminated array of argument strings (kernel pointers)
 *   envp       – NULL-terminated array of environment strings (kernel pointers)
 *   main_res   – result from elf_load() of the main binary
 *   interp_base– load base of ld.so (0 if no interpreter)
 *
 * Returns the initial RSP value to place in the thread's user_rsp.
 */
uint64_t elf_setup_stack(pagemap_t *pml4,
                         uint64_t   stack_top,
                         const char *const *argv,
                         const char *const *envp,
                         const elf_load_result_t *main_res,
                         uint64_t   interp_base);
