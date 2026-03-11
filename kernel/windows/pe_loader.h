#pragma once
#include <stdint.h>
#include <stddef.h>
#include "../../kernel/mm/vmm.h"

// Result of a successful PE64 load
typedef struct {
    uint64_t entry;          // virtual address of entry point
    uint64_t image_base;     // actual image base used
    uint64_t stack_reserve;  // from optional header
    uint64_t stack_commit;   // from optional header
} pe_load_result_t;

// Load a PE32+ (64-bit) executable image into the given pagemap.
// Returns 0 on success, negative on error.
int pe_load(const void *data, size_t size, pagemap_t *pm, pe_load_result_t *out);
