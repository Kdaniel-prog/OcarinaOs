#pragma once
#include <stdint.h>
#include "../../kernel/mm/vmm.h"
#include "../../kernel/vfs/vfs.h"
/* Per-process user address space: memory regions + demand paging. See docs/linux-abi.md ("Memory"). */

#define USER_SPACE_END      0x0000800000000000ULL
#define USER_PAGE_SIZE      4096ULL
#define USER_STACK_TOP      0x00007FFFFFFFF000ULL
#define USER_STACK_SIZE     (8ULL * 1024 * 1024)
#define USER_MMAP_TOP       0x00007F0000000000ULL
#define USER_MMAP_BOTTOM    0x0000000010000000ULL

typedef enum {
    REGION_ANONYMOUS,      /* zero-filled private memory */
    REGION_FILE_PRIVATE,   /* file contents, shared with the file copy-on-write */
    REGION_FILE_SHARED,    /* pages owned by the file: ramfs and memfd, or the page cache of a disk file */
    REGION_DEVICE,         /* contiguous device memory (framebuffer, /dev/shm) */
} region_kind_t;

typedef struct memory_region {
    uint64_t              start, end;
    uint32_t              protection;     /* PROT_* */
    region_kind_t         kind;
    vnode_t              *vnode;          /* file kinds; holds a vnode reference */
    uint64_t              file_offset;    /* file offset of start */
    uint64_t              file_bytes;     /* bytes of file data from start; the rest reads as zero */
    uint64_t              device_physical;
    int                   grows_down;
    struct memory_region *next;           /* sorted by start */
} memory_region_t;

typedef struct address_space {
    int              reference_count;
    pagemap_t       *pagemap;
    memory_region_t *regions;
    uint64_t         brk_start, brk_end;
} address_space_t;

typedef struct region_request {
    uint64_t      address;        /* hint, or the exact address with fixed */
    uint64_t      length;
    uint32_t      protection;
    region_kind_t kind;
    int           fixed;          /* replace whatever is mapped there */
    int           no_replace;     /* with fixed: fail with -EEXIST instead */
    int           grows_down;
    vnode_t      *vnode;
    uint64_t      file_offset;
    uint64_t      file_bytes;
    uint64_t      device_physical;
} region_request_t;

address_space_t *address_space_create(pagemap_t *pagemap);
/* Copies source into a new space on target_pagemap (fork): private pages become copy-on-write, shared pages shared. */
address_space_t *address_space_clone(address_space_t *source, pagemap_t *target_pagemap);
/* Drops a reference; the last one frees every page, the page tables and the PML4 (must not be the live CR3). */
void             address_space_release(address_space_t *space);

/* Returns the mapped start address or a negative errno. */
int64_t address_space_map(address_space_t *space, const region_request_t *request);
int     address_space_unmap(address_space_t *space, uint64_t start, uint64_t length);
int     address_space_protect(address_space_t *space, uint64_t start, uint64_t length, uint32_t protection);
/* msync of [start, end) (page aligned): 0, -ENOMEM when part of it is unmapped, or a write-back error. */
int     address_space_sync(address_space_t *space, uint64_t start, uint64_t end, int synchronous);
/* Resolves a page fault; returns 0, SEGV_MAPERR (no region) or SEGV_ACCERR (protection). */
int     address_space_handle_fault(address_space_t *space, uint64_t address, int write, int instruction_fetch);
/* Copies into user memory of a space that need not be active (execve stack, fork child). */
int     address_space_write(address_space_t *space, uint64_t address, const void *data, uint64_t length);
memory_region_t *address_space_find(address_space_t *space, uint64_t address);
