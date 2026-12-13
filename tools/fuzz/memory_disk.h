/* tools/fuzz/memory_disk.h — a block device whose sectors are a host buffer (the fuzzer input). */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "block/block.h"

#define MEMORY_DISK_SECTOR_SIZE 512

/* Copies size bytes into a new disk of at least minimum_bytes (zero-filled tail, so a truncated seed still looks like a whole volume) and registers it; NULL when it has fewer than two sectors. */
block_device_t *memory_disk_register(const uint8_t *image, size_t size, size_t minimum_bytes);
void memory_disk_unregister(block_device_t *device);
