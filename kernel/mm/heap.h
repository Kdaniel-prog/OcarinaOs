#pragma once
#include <stdint.h>
#include <stddef.h>

void  heap_init(void);
void *kmalloc(size_t size);
void  kfree(void *ptr);
void  heap_stats(uint64_t *used, uint64_t *free_bytes, uint64_t *total);
