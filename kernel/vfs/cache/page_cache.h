/* kernel/vfs/cache/page_cache.h — page cache for disk file contents, shared by private mappings (see docs/kernel/memory.md). */
#pragma once
#include <stdint.h>
#include "vfs/vfs.h"

struct reclaim_scope;

/* vnode_ops.read_page for disk filesystems: the cached page with a reference for the caller, 0 when out of memory. */
uint64_t page_cache_read_page(vnode_t *vnode, uint64_t page_index);
/* vnode_ops.page: the same page for MAP_SHARED; msync and munmap write it back (docs/kernel/filesystems.md#durability). */
uint64_t page_cache_shared_page(vnode_t *vnode, uint64_t page_index);
/* vfs_write copies what it wrote into cached pages, so mappings and later reads see it. */
void     page_cache_write_through(vnode_t *vnode, uint64_t offset, const void *buffer, uint64_t length);
/* vfs_read copies shared-mapped pages over what the disk returned: they may hold data not written back yet. */
void     page_cache_read_shared(vnode_t *vnode, uint64_t offset, void *buffer, uint64_t length);
/* Remembers that a MAP_SHARED mapping wrote the page (its PTE dirty bit), so it is written back later. */
void     page_cache_mark_dirty(vnode_t *vnode, uint64_t page_index);
/* Writes the dirty pages of vnode (of every file when NULL) back: fsync, msync, sync and vnode eviction. */
int      page_cache_write_back(vnode_t *vnode);
/* Drops cached pages of [offset, offset + length) after a truncate or when a vnode is evicted. */
void     page_cache_invalidate(vnode_t *vnode, uint64_t offset, uint64_t length);
/* Frees up to page_count inactive pages of scope (NULL = any) that no mapping uses, oldest first; returns the number freed. */
uint64_t page_cache_reclaim(uint64_t page_count, struct reclaim_scope *scope);
uint64_t page_cache_pages(void);
uint64_t page_cache_inactive_pages(void);
/* physical is still the cached page of (vnode, page_index), so a mapping of it can be dropped and faulted in again. */
int      page_cache_holds(const vnode_t *vnode, uint64_t page_index, uint64_t physical);
