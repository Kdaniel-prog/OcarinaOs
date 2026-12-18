#pragma once
#include <stdint.h>
#include <stddef.h>
#include "mm/virtual/vmm.h"

/* Maps a Mach-O 64-bit executable into pagemap and stores its entry point: 0, or -1 for a bad image or no memory. */
int macho_load(const void *data, size_t size, pagemap_t *pagemap, uint64_t *entry);
