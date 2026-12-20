/* distribution/installer/swap.h — a Linux swap area header (mkswap: SWAPSPACE2, version 1), see docs/desktop/installer.md. */
#pragma once
#include "block_file.h"

/* Writes the header page of a swap area over the whole partition; swapon(2) takes it. */
int swap_format(const block_file_t *partition, const char *label);
