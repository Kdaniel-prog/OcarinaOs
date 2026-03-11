#pragma once
#include <stdint.h>
#include <stddef.h>
#include "mm/vmm.h"

typedef struct {
    uint64_t    entry;          /* virtual entry point (RIP)         */
    uint64_t    load_base;      /* lowest mapped vmaddr              */
} macho_load_result_t;

/* Load a Mach-O 64-bit executable into the given pagemap.
   Returns 0 on success, -1 on failure.                              */
int macho_load(const void *data, size_t size,
               pagemap_t *pagemap, macho_load_result_t *out);
