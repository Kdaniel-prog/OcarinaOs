# Memory management

Kernel memory lives in `kernel/mm/`. User address spaces (regions, page faults, `fork`) live in
`kernel/linux/address_space.c` and are described in [linux-abi.md](linux-abi.md#memory).

| File | What |
|------|------|
| `pmm.c/h` | Physical page allocator: binary buddy system, page reference counts, per-tag page counters |
| `heap.c/h` | Kernel heap: slab caches (`kmalloc`, `slab_allocate`, `kfree`), per-tag byte counters, debug red zones |
| `vmm.c/h` | Page tables, HHDM helpers, MMIO window |
| `dma.c/h` | Zeroed, physically contiguous DMA buffers on top of the PMM |
| `memory_tag.h` | Subsystem tags used for accounting |
| `memory_report.c/h` | `/proc/meminfo`, `/proc/memory_tags` and the `[MEM]` boot log |

## Physical pages: binary buddy allocator

`pmm.c` is a **binary buddy allocator** (Knuth, TAOCP vol. 1; the same scheme as Linux's page allocator).
Free memory is kept as blocks of 2^order pages, order 0 (4 KiB) to 18 (1 GiB), one doubly linked free list per order.
The list links live inside the free block itself (through the HHDM), so free memory costs no metadata.

- **Allocate 2^k pages:** take the first block of the smallest non-empty order ≥ k and split it in halves, putting
  each unused upper half on the list one order lower. O(log n) with n = pages of RAM (at most 19 steps).
- **Free:** the buddy of block `p` at order k is `p XOR 2^k`. While the buddy is a free block of the same order, unlink
  it (O(1), doubly linked) and merge. O(log n).
- **`pmm_allocate_contiguous(n)`** takes a block of order ⌈log2 n⌉ and frees the tail pages beyond n at once, so a
  3-page request costs 3 pages, not 4. Requests up to 1 GiB succeed whenever a large enough aligned block is free.
  The old bitmap scan was O(n) per page and O(n·k) per contiguous run.

Every page has an 8-byte `page_frame_t` in a table placed at boot in the first large usable region (about 0.2% of
RAM): reference count, accounting tag, free-block order and flags (`FRAME_FREE`, `FRAME_RESERVED` for holes and
non-RAM). Physical page 0 is never handed out, because 0 means "out of memory".

**Reference counts.** An allocation returns pages with one reference each; `pmm_free` drops one, and the page goes
back to the buddy lists when the last reference is gone. `pmm_page_reference(physical)` adds one to an allocated page
and returns 0 for memory the PMM does not manage (framebuffer, MMIO), so callers can use it on any physical address.
User mappings of device RAM (GEM buffers, `/dev/shm`) and of shared file pages take such a reference, so the owner may
free its pages while they are still mapped. `pmm_free` of a page that is already free prints `[PMM] error: …`.

**Locking.** One spinlock (`spinlock_acquire_save`, so interrupt handlers may allocate) guards the lists and counters.
**No per-CPU page caches yet:** user code runs on every CPU, but kernel code still runs under the one kernel lock
([scheduler.md](scheduler.md#kernel-lock)), so allocations are serialized anyway and a per-CPU cache would only hold
pages back. Add them when the kernel lock is split: a small array of order-0 pages in `per_cpu_t`, filled and drained
in batches under `pmm_lock`, drained by `pmm_allocate_contiguous` before it fails.

## Kernel heap: slab caches

`heap.c` has no arena of its own: it takes pages from the PMM when it needs them and gives empty ones back, so it
grows with demand (up to free RAM) and costs nothing it does not use. Slab pages are charged to the `memory` tag.

- **Slabs.** A slab is one 4 KiB page cut into equal slots. Its header sits at the start of the page: magic, owning
  cache, free count, a free list threaded through the free slots, and one tag byte per slot (the accounting tag, or
  `0xFF` = free). `kfree` rounds the pointer down to the page to find the header, so there is no per-object header and
  no search. Allocation and free are O(1).
- **`kmalloc(size)`** picks the smallest of eight size classes: 16, 32, 64, 128, 256, 512, 1008, 2016 bytes (the last
  two fill a page with 4 and 2 slots exactly). Larger requests take a **PMM block** (`pmm_allocate_block`): whole
  pages charged to the caller's tag, no header, so `kmalloc(4096)` costs exactly one page. Slab slots are never
  page-aligned (the header comes first), so a page-aligned pointer tells `kfree` it is a block; the PMM marks the
  block's first page `FRAME_BLOCK_HEAD` and the rest `FRAME_BLOCK_TAIL`, so `pmm_free_block` finds its length.
- **Dedicated caches** for hot fixed-size objects whose size falls between classes:
  `static slab_cache_t cache = SLAB_CACHE(type);` and `slab_allocate(&cache)`; `kfree` frees them like any heap
  pointer. Used for `thread_t` (168 bytes, 24 per page instead of 15) and `memory_region_t` (72 bytes, 55 per page
  instead of 31). `vnode_t` and `open_file_t` are exactly 64 bytes, so the 64-byte class already packs them.
- **Partial list.** Each cache keeps a doubly linked list of slabs that have a free slot, and at most **one** fully
  free slab; a second empty slab goes straight back to the PMM. Idle cost: at most one spare page per cache.
- **Locking.** One spinlock per cache (`spinlock_acquire_save`), taken before the PMM lock; counters are atomic.
- Network packets do not use the heap: drivers receive into their DMA rings and the stack works on static frames.
- **No fixed object pools** for AF_UNIX sockets (endpoint from the 1008-byte class + a one-page receive ring, on a list
  for path lookup) and `/dev/shm` objects: they are allocated per object. The Windows handle table is still one
  global array (moves to per-process tables with SEC-4).

## User memory: copy-on-write and the page cache

User address spaces live in `kernel/linux/address_space.c`; pages are mapped on the first fault (demand paging). Two
software bits in each PTE say what the mapping owns: `PTE_OWNED_PAGE` (the PTE holds one PMM reference, dropped on
unmap) and `PTE_COPY_ON_WRITE` (the page is shared read-only; a write gets a private copy).

- **fork** shares every private page: one more reference, both PTEs read-only + copy-on-write, one TLB flush. A
  write fault copies the page, unless the faulting space holds the only reference, then the PTE just becomes writable.
  The leak-test boot (3 × 200 stress rounds) dropped from about 127 s to 47 s.
- **Private file mappings** map a page that lies wholly inside the file data straight from `vnode_ops.read_page`,
  read-only and copy-on-write: boot modules (glibc in `/lib`, no reference needed, they live forever), ramfs pages, or
  the page cache for ext4 and FAT. So each library page exists once however many processes map it. The partial last
  page of a segment (file data followed by zeroed `.bss`) is still a private copy.
- **Page cache** (`kernel/vfs/page_cache.c`): a hash of (vnode, page index) → page, sized from RAM on first use (one bucket per 16 pages, 1024 to 65536 buckets), an LRU list, and a list of each vnode's pages, so invalidating a file visits only its own cached pages.
  `page_cache_read_page` returns the page with a reference for the mapping; a miss reads the page with `vfs_read`
  outside the lock. `vfs_write` copies the written bytes into cached pages, so private mappings that have not copied
  a page yet see the new data (as on Linux); `vfs_truncate` drops the pages past the new end. A filesystem drops a
  vnode's pages when it frees the vnode, so a vnode pointer is a stable key while pages are cached.
- **Shared file pages:** `page_cache_shared_page` hands the same pages to `MAP_SHARED` mappings of ext4, FAT and
  exFAT files. `vfs_read` copies shared-mapped pages over what the disk returned. The PTE dirty bit goes to the page
  cache (`page_cache_mark_dirty`) at `munmap`, exit and `msync`; dirty pages sit on a list and `page_cache_write_back`
  writes them at `msync(MS_SYNC)`, `fsync`, `sync` and when the vnode is freed
  ([filesystems.md](filesystems.md#durability-and-corrupt-disks)).
- **Reclaim.** A cached page whose reference count is 1 is used by no mapping; dirty pages wait for their write-back. `page_allocate_reclaiming` (every user
  page allocation) frees up to 32 such pages, oldest first, when free RAM drops under 1/64 of RAM (at least 1 MiB) or
  an allocation fails. `MemAvailable` = free + cached pages, `Cached` = page-cache pages.

Not done yet (backlog S6): `read`/`write` served from the cache (they still go to the disk and only keep the cache
current), a metadata buffer cache, readahead, two-list LRU or CLOCK-Pro, and a writeback thread.

## Accounting

Every page and every heap allocation is charged to a **subsystem tag** (`memory_tag_t`): kernel, memory, scheduler,
linux, windows, macos, filesystem, network, graphics, drivers, linux_compatibility. Callers do not pass the tag:
`kmalloc(size)`, `pmm_alloc()`, `pmm_alloc_contiguous(n)` and `dma_allocate(n, buffer)` are macros that add
`MEMORY_TAG`, and the Makefile defines `MEMORY_TAG` for every kernel object from its directory (for example
`kernel/linux/*.o` → `MEMORY_TAG_LINUX`, `hal/net/*.o` → `MEMORY_TAG_NETWORK`). A file that allocates on behalf of
another subsystem can call `heap_allocate(size, tag)` or `pmm_allocate_page(tag)` directly. The PMM stores the tag of
each page in its page frame entry, the heap stores it in the slab's per-slot tag byte (large allocations are PMM pages with the caller's tag), so a
free decrements the right counter.

The counters are visible in three places:

- `/proc/meminfo`, Linux format (`Key:` padded to 16 columns, value right-aligned in 8, then ` kB`). `MemTotal` is
  the usable RAM the PMM manages, `MemFree` the free pages, `MemAvailable` the free pages plus the page cache.
  `Slab`/`SUnreclaim` report the pages the heap holds (used or free slots). Tools such as `free` and glibc's `sysinfo` users read it.
- `/proc/memory_tags` (OcarinaOs only): one line per tag with its pages and heap bytes, then a `total` line.
- The serial log: `kmain` prints `[MEM] free … kB of … kB, heap … bytes in use` and one `[MEM]` line per tag after
  `All subsystems ready`.

## Heap debugging

`make KERNEL_DEBUG_HEAP=1` (off by default, `HEAP_DEBUG` in the code) turns on:

- **Red zones:** 16 bytes before every allocation (its first 4 bytes store the requested size) and the rest of the slot
  after it, filled with `0xFD` and checked by `kfree`.
- **Poison on free:** freed slots are filled with `0x6B`, so a use after free reads an obvious pattern.
- **Double-free and bad-pointer detection:** `kfree` of a free slot, of a pointer that is not a slot start, or of a page without the slab magic prints
  `[HEAP] PANIC: …` with the address and halts. Without the debug option the same check prints `[HEAP] error: …` and
  ignores the call.
