/* kernel/vfs/page_cache.h — page cache for disk file contents, shared by private mappings (see docs/memory.md). */
#pragma once
#include <stdint.h>
#include "vfs.h"
#include "mm/memory_tag.h"

/* vnode_ops.read_page for disk filesystems: the cached page with a reference for the caller, 0 when out of memory. */
uint64_t page_cache_read_page(vnode_t *vnode, uint64_t page_index);
/* Drops cached pages of [offset, offset + length) after a write or truncate (vfs_write/vfs_truncate call it). */
void     page_cache_invalidate(vnode_t *vnode, uint64_t offset, uint64_t length);
/* Frees up to page_count cached pages that no mapping uses, least recently used first; returns the number freed. */
uint64_t page_cache_reclaim(uint64_t page_count);
uint64_t page_cache_pages(void);
/* A page for user memory: from the PMM, or after reclaiming cache pages when RAM runs short; NULL when both fail. */
void    *page_allocate_reclaiming(memory_tag_t tag);
