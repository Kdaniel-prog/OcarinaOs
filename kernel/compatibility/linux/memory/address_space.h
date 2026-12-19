#pragma once
#include <stdint.h>
#include "mm/virtual/vmm.h"
#include "vfs/vfs.h"
#include "mm/virtual/user_memory.h"
#include "lib/data_structures/range_tree.h"
#include "mm/reclaim/reclaim.h"
#include "lib/locks/read_write_lock.h"
/* Per-process user address space: memory regions + demand paging. See docs/kernel/linux-abi.md ("Memory") and
   docs/kernel/memory.md ("Address-space lock"). */

#define USER_PAGE_SIZE      4096ULL
#define USER_STACK_TOP      0x00007FFFFFFFF000ULL
#define USER_STACK_GUARD_GAP (256ULL * USER_PAGE_SIZE)   /* Linux stack_guard_gap: mmap never fills it */
#define USER_MMAP_TOP       0x00007F0000000000ULL
#define USER_MMAP_BOTTOM    0x0000000010000000ULL
#define USER_EXECUTABLE_BASE 0x0000555555554000ULL   /* Linux ELF_ET_DYN_BASE: two thirds of the address space */
#define LAYOUT_MMAP_RANDOM_MASK  ((1ULL << 28) - 1)
#define LAYOUT_STACK_RANDOM_MASK 0x3FFFFFULL
#define LAYOUT_STACK_GAP_LIMIT   8192
#define LAYOUT_BRK_RANDOM_MASK   ((1ULL << 18) - 1)
#define USER_MMAP_MINIMUM_ADDRESS 0x10000ULL   /* Linux vm.mmap_min_addr default: page 0 stays unmapped */

typedef enum {
    REGION_ANONYMOUS,      /* zero-filled private memory */
    REGION_FILE_PRIVATE,   /* file contents, shared with the file copy-on-write */
    REGION_FILE_SHARED,    /* pages owned by the file: ramfs and memfd, or the page cache of a disk file */
    REGION_DEVICE,         /* contiguous device memory (framebuffer, /dev/shm) */
} region_kind_t;

typedef struct memory_region {
    range_node_t          range;          /* [range.start, range.end) in the space's region tree */
    uint32_t              protection;     /* PROT_* */
    region_kind_t         kind;
    vnode_t              *vnode;          /* file kinds; holds a vnode reference */
    uint64_t              file_offset;    /* file offset of start */
    uint64_t              file_bytes;     /* bytes of file data from start; the rest reads as zero */
    uint64_t              device_physical;   /* physical address of start (REGION_DEVICE) */
    uint8_t               grows_down;
    uint8_t               write_denied;   /* shared mapping of a file opened without write access (Linux !VM_MAYWRITE) */
    uint8_t               locked;         /* mlock: resident, never reclaimed (Linux VM_LOCKED) */
    uint8_t               no_reserve;     /* MAP_NORESERVE outside vm.overcommit_memory=2 (Linux VM_NORESERVE) */
    uint8_t               committed;      /* charged to Committed_AS (Linux VM_ACCOUNT) */
} memory_region_t;

/* Per-exec layout; random like Linux unless the process has ADDR_NO_RANDOMIZE (see docs/kernel/linux-abi.md, "Memory"). */
typedef struct address_space_layout {
    uint64_t executable_base;    /* load address of a PIE (ET_DYN) executable */
    uint64_t mmap_top;           /* top-down mmap search starts below it; the dynamic loader is loaded at it */
    uint64_t stack_top;          /* end of the initial stack region */
    uint64_t stack_gap;          /* bytes left free below stack_top, 16-byte aligned, below 8 KiB (arch_align_stack) */
    uint64_t brk_gap;            /* page-aligned gap between the image end and the heap start, below 1 GiB */
} address_space_layout_t;

/* Byte limits from the owner's rlimits (RLIM_INFINITY = none); see docs/kernel/memory.md ("Limits"). */
typedef struct address_space_limits {
    uint64_t stack;              /* RLIMIT_STACK: size of a grows-down region */
    uint64_t data;               /* RLIMIT_DATA: private writable mappings that are not stacks */
    uint64_t total;              /* RLIMIT_AS: every mapping */
    uint64_t locked;             /* RLIMIT_MEMLOCK: mlock'ed mappings */
} address_space_limits_t;

typedef struct address_space {
    int                    reference_count;   /* atomic: the processes using the space, reclaim and swapoff walks */
    read_write_lock_t      lock;          /* shared: page faults and reclaim; exclusive: changes to the region tree */
    pagemap_t             *pagemap;
    range_tree_t           regions;       /* memory_region_t by address, largest free gap per subtree */
    uint64_t               brk_start, brk_end;
    uint64_t               vdso_image;    /* AT_SYSINFO_EHDR; its clock page is the page below (/proc/<pid>/maps names) */
    address_space_layout_t layout;
    address_space_limits_t limits;
    uint64_t               total_bytes;   /* Linux total_vm */
    uint64_t               data_bytes;    /* Linux data_vm */
    uint64_t               locked_bytes;  /* Linux locked_vm */
    uint64_t               committed_bytes;   /* this space's part of Committed_AS */
    uint8_t                lock_future;   /* mlockall(MCL_FUTURE): new mappings are locked */
    uint64_t               resident_high_water;   /* peak resident pages seen when a large range was released (see address_space_note_high_water) */
    uint64_t               argument_start, argument_end;         /* argv strings of the startup stack (/proc/<pid>/cmdline) */
    uint64_t               environment_start, environment_end;   /* envp strings (/proc/<pid>/environ) */
    uint64_t               swap_in_count;   /* faults that read a page back from swap (major faults) */
    uint64_t               reclaim_cursor;   /* the page-table clock of reclaim resumes here */
} address_space_t;

/* Pages of a space, counted by a page table walk (/proc/self/status, OOM scores). */
typedef struct address_space_usage {
    uint64_t resident_pages;
    uint64_t swapped_pages;
    uint64_t page_table_pages;
} address_space_usage_t;

typedef enum { LOCK_NONE, LOCK_ON_FAULT, LOCK_POPULATE } lock_mode_t;

typedef struct page_fault {
    uint64_t address;
    uint8_t  write;
    uint8_t  instruction_fetch;
} page_fault_t;

typedef struct region_request {
    uint64_t      address;        /* hint, or the exact address with fixed */
    uint64_t      length;
    uint32_t      protection;
    region_kind_t kind;
    int           fixed;          /* replace whatever is mapped there */
    int           no_replace;     /* with fixed: fail with -EEXIST instead */
    int           grows_down;
    int           write_denied;   /* mprotect may not add PROT_WRITE */
    int           no_reserve;     /* MAP_NORESERVE */
    vnode_t      *vnode;
    uint64_t      file_offset;
    uint64_t      file_bytes;
    uint64_t      device_physical;
} region_request_t;

/* mremap(2) arguments after the flag checks. */
typedef struct remap_request {
    uint64_t old_address, old_length, new_length;
    uint64_t new_address;         /* with fixed */
    int      may_move;            /* MREMAP_MAYMOVE */
    int      fixed;               /* MREMAP_FIXED */
} remap_request_t;

address_space_t *address_space_create(pagemap_t *pagemap);
/* Picks the layout of a new image: the fixed classic layout, or random bases with Linux's entropy. */
void             address_space_choose_layout(address_space_t *space, int randomize);
/* Copies source into a new space on target_pagemap (fork): private pages become copy-on-write, shared pages shared. */
address_space_t *address_space_clone(address_space_t *source, pagemap_t *target_pagemap);
void             address_space_retain(address_space_t *space);
/* Drops a reference; the last one frees every page, the page tables and the PML4 (must not be the live CR3). */
void             address_space_release(address_space_t *space);
/* Another process (CLONE_VM) or a reclaim walk holds the space too. */
int              address_space_shared_by_others(const address_space_t *space);

/* Returns the mapped start address or a negative errno. */
int64_t address_space_map(address_space_t *space, const region_request_t *request);
int     address_space_unmap(address_space_t *space, uint64_t start, uint64_t length);
int     address_space_protect(address_space_t *space, uint64_t start, uint64_t length, uint32_t protection);
/* Linux brk: moves the program break to requested; returns the new break, or the old one when it cannot move. */
uint64_t address_space_set_break(address_space_t *space, uint64_t requested);
/* Moves, grows or shrinks a mapping, moving its page table entries (Linux mremap); new address or negative errno. */
int64_t address_space_remap(address_space_t *space, const remap_request_t *request);
/* MADV_DONTNEED of [start, end): drops the pages, the next touch refills them from the region's backing. */
int     address_space_discard(address_space_t *space, uint64_t start, uint64_t end);
/* MADV_FREE of [start, end): private anonymous pages are freed by reclaim unless they are written again. */
int     address_space_lazy_free(address_space_t *space, uint64_t start, uint64_t end);
/* mlock (LOCK_POPULATE also faults the pages in), mlock2(MLOCK_ONFAULT) or munlock (LOCK_NONE) of [start, end). */
int     address_space_lock(address_space_t *space, uint64_t start, uint64_t end, lock_mode_t mode);
/* mlockall / munlockall: every current mapping, and with future also the ones made later. */
int     address_space_lock_all(address_space_t *space, lock_mode_t mode, int current, int future);
void    address_space_usage(address_space_t *space, address_space_usage_t *usage);
/* Records the resident size as peak if it is the largest so far; the release paths call it before dropping 1 MiB or more. */
void    address_space_note_high_water(address_space_t *space);
/* One step of the reclaim clock over this space's page tables (see docs/kernel/memory.md, "Reclaim"). */
void    address_space_reclaim(address_space_t *space, reclaim_scan_t *scan);
/* msync of [start, end) (page aligned): 0, -ENOMEM when part of it is unmapped, or a write-back error. */
int     address_space_sync(address_space_t *space, uint64_t start, uint64_t end, int synchronous);
/* For a fault with interrupts off: never sleeps (lock taken only when free, no reclaim, no file read); 1 when resolved. */
int     address_space_fault_without_waiting(address_space_t *space, const page_fault_t *fault);
/* Resolves any page fault without the kernel lock; may sleep (reclaim, swap-in, file reads). Returns 0, SEGV_MAPERR
   (no region or no memory) or SEGV_ACCERR (protection). */
int     address_space_handle_fault(address_space_t *space, const page_fault_t *fault);
/* Keeps page faults out of the space while process state they read changes (a cgroup move); may sleep. */
void    address_space_exclusive_acquire(address_space_t *space);
void    address_space_exclusive_release(address_space_t *space);
/* Keeps the region tree as it is for a lookup without the kernel lock (futex keys); may sleep. */
void    address_space_shared_acquire(address_space_t *space);
void    address_space_shared_release(address_space_t *space);
/* swapoff: brings every page of swap area back into memory; 0 or -ENOMEM. */
int     address_space_swap_in_area(address_space_t *space, uint32_t area);
/* Copies the present pages from [address, address + length) of a space that need not be active; returns the bytes read (stops at the first absent page). */
uint64_t address_space_read(address_space_t *space, uint64_t address, void *buffer, uint64_t length);
/* Copies into user memory of a space that need not be active (execve stack, fork child); obeys PROT_WRITE. */
int     address_space_write(address_space_t *space, uint64_t address, const void *data, uint64_t length);
/* 0 when pinned_bytes more bytes stay within RLIMIT_MEMLOCK beside the mlocked ones, else -ENOMEM. */
int     address_space_pin_allowed(address_space_t *space, uint64_t pinned_bytes);
/* Long-term pins the pages of [address, address + page_count pages): physical[] gets their addresses; 0, -EFAULT or -ENOMEM. */
int     address_space_pin(address_space_t *space, uint64_t address, uint64_t page_count, uint64_t *physical);
void    address_space_unpin(const uint64_t *physical, uint64_t page_count);
/* Region lookups outside this file hold the space shared; every change to the tree holds it exclusively. */
memory_region_t *address_space_find(address_space_t *space, uint64_t address);
/* The first region ending above address (so the next one after a region is next_region(space, region->range.end)); NULL at the end. */
memory_region_t *address_space_next_region(address_space_t *space, uint64_t address);
