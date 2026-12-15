/* distribution/userspace/installer/block_file.h — a disk or partition device node written at byte offsets. */
#pragma once
#include <stdint.h>

typedef struct {
    int      descriptor;
    uint32_t sector_size;
    uint64_t byte_count;
} block_file_t;

/* Opens the node read-write and reads its size and logical sector size; 0 or -1. */
int block_file_open(block_file_t *file, const char *path);
void block_file_close(const block_file_t *file);
int block_file_read(const block_file_t *file, uint64_t offset, void *buffer, uint64_t length);
int block_file_write(const block_file_t *file, uint64_t offset, const void *buffer, uint64_t length);
int block_file_zero(const block_file_t *file, uint64_t offset, uint64_t length);
/* Makes everything written durable. */
int block_file_flush(const block_file_t *file);
/* Asks the kernel to read the partition table again, so /dev/<disk>N nodes appear. */
int block_file_reread_partitions(const block_file_t *file);
