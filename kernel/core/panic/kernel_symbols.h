/* kernel/core/panic/kernel_symbols.h — function names for backtraces, from the table tools/link_kernel.sh embeds (docs/kernel/logging.md). */
#pragma once
#include <stdint.h>

/* Name of the function containing address, or NULL; *offset and *size describe the position inside it. */
const char *kernel_symbols_lookup(uint64_t address, uint64_t *offset, uint64_t *size);
