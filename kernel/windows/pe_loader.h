#pragma once
#include <stdint.h>
#include <stddef.h>
#include "../../kernel/mm/vmm.h"

/* Maps a PE32+ (64-bit) image into pagemap and stores its entry point: 0, or -1 for a bad image or no memory. */
int pe_load(const void *data, size_t size, pagemap_t *pagemap, uint64_t *entry);
