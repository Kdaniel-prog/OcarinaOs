/* tools/fuzz/memory_disk.h — a block device whose sectors are a host buffer (the fuzzer input). */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "block/block.h"

#define MEMORY_DISK_SECTOR_SIZE 512

/* Copies size bytes (rounded down to whole sectors) into a new disk and registers it; NULL when fewer than two sectors. */
block_device_t *memory_disk_register(const uint8_t *image, size_t size);
void memory_disk_unregister(block_device_t *device);
