# Memory management

Kernel memory lives in `kernel/mm/`. User address spaces (regions, page faults, `fork`) live in
`kernel/compatibility/linux/memory/address_space.c` and are described in [linux-abi.md](linux-abi.md#memory).

| File | What |
|------|------|
| `pmm.c/h` | Physical page allocator: binary buddy system, page reference counts, per-tag page counters |
| `heap.c/h` | Kernel heap: slab caches (`kmalloc`, `slab_allocate`, `kfree`), per-tag byte counters, debug red zones |
| `vmm.c/h` | Page tables, HHDM helpers, page-table range walker, the MMIO window (`ioremap`/`iounmap`), firmware-table mappings, the W^X self-test ([kernel-hardening.md](kernel-hardening.md#kernel-page-tables-sec-3)) |
| `kernel_stack.c/h` | 16 KiB kernel stacks (threads and IST) in their own range at `0xFFFFFE0000000000` (PML4 entry 508), each above 16 KiB of unmapped guard pages; next-fit slot bitmap, freed slots reused after one batched `tlb_shootdown_kernel` per 32 ([kernel-hardening.md](kernel-hardening.md#kernel-stacks-sec-7)) |
| `dma.c/h` | Zeroed, physically contiguous DMA buffers under a device address limit, and the DMA self-test |
| `page_runs.c/h` | Scatter-gather page runs for big device buffers (like a Linux `sg_table`): runs of up to 2 MiB that halve when memory is fragmented, kept in page-sized chunks (up to 64 runs in a small heap array instead, so a small buffer costs bytes, not a page), binary search by page; used for GEM objects and execbuffer staging ([drivers/graphics.md](../drivers/graphics.md)) |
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

**Zones (Linux `ZONE_DMA32` and `ZONE_NORMAL`).** Each zone has its own free lists: pages below 4 GiB in DMA32, the
rest in NORMAL. A 4 GiB boundary is aligned for every order, so a block and its buddy are always in the same zone.
Ordinary allocations try NORMAL first and fall back to DMA32, so the memory that 32-bit DMA devices need stays free as
long as possible. `pmm_allocate_below(n, highest_address, tag)` serves a device's DMA mask: a mask that covers all RAM
uses every zone, a 32-bit mask only DMA32. No ISA zone (below 16 MiB): no supported device needs one.

Every page has an 8-byte `page_frame_t` in a table placed at boot in the first large usable region (about 0.2% of
RAM): reference count, accounting tag, free-block order, flags and pin count (`FRAME_FREE`, `FRAME_RESERVED` for holes and
non-RAM). Physical page 0 is never handed out, because 0 means "out of memory". One range can be kept out before
`pmm_init` with `pmm_reserve_before_init` (the 64 KiB ramoops region of [crash-capture.md](crash-capture.md)): its pages
stay `FRAME_RESERVED` and the frame table is placed around it.

**Reference counts.** An allocation returns pages with one reference each; `pmm_free` drops one, and the page goes
back to the buddy lists when the last reference is gone. `pmm_page_reference(physical)` adds one to an allocated page
and returns 0 for memory the PMM does not manage (framebuffer, MMIO), so callers can use it on any physical address.
User mappings of device RAM (GEM buffers, `/dev/shm`) and of shared file pages take such a reference, so the owner may
free its pages while they are still mapped. `pmm_page_pin` / `pmm_page_unpin` add a long-term pin (a reference plus a 1-byte pin count in the frame, at most 255): fork copies a pinned private page for the child instead of sharing it copy-on-write, so the parent keeps the pinned page (io_uring registered buffers, [linux-abi.md](linux-abi.md#io_uring)). `pmm_free` of a page that is already free prints `[PMM] error: …`.

**Locking.** One spinlock (`spinlock_acquire_save`, so interrupt handlers may allocate) guards the lists and counters.
**No per-CPU page caches yet:** user code runs on every CPU, but kernel code still runs under the one kernel lock
([scheduler.md](scheduler.md#kernel-lock)), so allocations are serialized anyway and a per-CPU cache would only hold
pages back. Add them when the kernel lock is split: a small array of order-0 pages in `per_cpu_t`, filled and drained
in batches under `pmm_lock`, drained by `pmm_allocate_contiguous` before it fails.

## DMA buffers and device memory

**DMA buffers.** `dma_allocate(page_count, address_limit, &buffer)` returns zeroed, physically contiguous pages whose
last byte lies at or below `address_limit` (the device's DMA mask: `DMA_LIMIT_32_BIT` or `DMA_LIMIT_64_BIT`). Drivers
pass what the device reports: AHCI `CAP.S64A`, HDA `GCAP.64OK`, xHCI `HCCPARAMS1.AC64` (per controller, also used
by the USB class drivers), and RTL8139 and r8169 always ask for 32 bits. NVMe, virtio and e1000/igc use 64 bits. The
shared block bounce buffer stays below 4 GiB because one buffer serves every disk driver. The Linux shim's
`dma_alloc_coherent` allocates under the device's `coherent_dma_mask` (32 bits without a device). There is no IOMMU and
no bounce buffering, so the bus address is the physical address. Every allocation is counted, and the boot line
`[DMA] self-test: N buffers, M above 4 GiB, every buffer within its device's DMA limit` checks them (smoke step 4 boots
with 6 GiB, so most buffers really lie above 4 GiB).

**Device memory (`ioremap`).** BARs and other MMIO are mapped into a 512 GiB kernel window of its own
(`MMIO_WINDOW_BASE`, PML4 entry 507). Its page directory pointer table is created at boot, so every page map shares it.
- `vmm_map_mmio(physical, size)` maps uncached (PCD + PWT, PAT entry 3); `vmm_map_mmio_write_combining` uses PAT
  entry 5, which is WC in Limine's PAT layout (WB, WT, UC-, UC, WP, WC; Limine maps the framebuffer with it too). The
  shim's `ioremap` and `ioremap_wc` call them. Both return NULL when the window or memory is exhausted, and every caller
  checks it.
- Virtual ranges come from a **range tree** (`kernel/lib/data_structures/range_tree.c`, below): the highest free gap that fits, found in
  O(log n). A mapping of 2 MiB or more gets a 2 MiB-aligned range shifted by the physical address's offset within
  2 MiB, so every fully covered 2 MiB block is one large page and only the edges use 4 KiB pages. A 2 GiB BAR costs one
  page directory and no page tables.
- `vmm_unmap_mmio(address)` (`iounmap`) takes any address inside a mapping: it clears the leaves, shoots the range down
  on every CPU (`tlb_shootdown_kernel_range`, a full flush above 33 pages), and only then frees the page tables that
  became empty and gives the range back.
- The ACPI reset register is mapped only for the reset write and unmapped if the machine is still running.
- Boot self-test: a 2 GiB write-combining BAR at 256 GiB (never touched) is mapped and unmapped 100 times, each time
  with write-combining 2 MiB pages; an unaligned 4-byte register keeps its page offset; a request larger than the
  window returns NULL; no page table is leaked. It prints `OCARINA-IOREMAP-OK`.

**Linux page array (vmemmap).** When the Linux driver shim is linked, `kmain` reserves a range at `0xFFFFEA0000000000`
(PML4 entry 468) for an array of Linux `struct page` (56 bytes per physical page), like `kernel_stack_initialize`, so
every page map shares it. Nothing is mapped up front. `kernel_bridge.c` maps one zero-filled, NX backing page
(`MEMORY_TAG_LINUX_COMPATIBILITY`) when the shim hands out a physical page that the backing page covers: one 4 KiB
page for 73 pages (about 292 KiB of RAM), 1.4% of the RAM the shim ever used, and no cost at all without the shim. Frames the
Linux page API owns are PMM blocks of tag `MEMORY_TAG_LINUX_PAGES` (`pmm_allocate_block_below`, which `pmm_allocate_block`
now wraps); `pmm_page_tag(physical)` tells the owner. Details: [drivers/linux-driver-compatibility.md](../drivers/linux-driver-compatibility.md#pages-vmemmap-and-page-pools).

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
  pointer. Used for `thread_t` (168 bytes, 24 per page instead of 15) and `memory_region_t` (120 bytes with its tree node, 33 per page
  instead of 31 in the 128-byte class). `vnode_t` and `open_file_t` are exactly 64 bytes, so the 64-byte class already packs them.
- **Partial list.** Each cache keeps a doubly linked list of slabs that have a free slot, and at most **one** fully
  free slab; a second empty slab goes straight back to the PMM. Idle cost: at most one spare page per cache.
- **Per-CPU caches** (Linux SLUB's per-CPU freelists). Each CPU keeps up to 8 free slots of every size class in a
  page made at its first allocation. `kmalloc` and `kfree` of a size class take and return slots there with interrupts
  off and no lock, so an alloc/free pair on one CPU touches no shared cache line. An empty cache takes 4 slots from the
  slabs, and a full one gives its oldest 4 back, each under one cache-lock hold. Slots in a CPU cache keep their
  free tag, so a double free is still caught: the tag byte is swapped atomically. The byte counters per tag are per
  CPU and summed by `heap_tag_bytes`. Idle cost: one page per CPU plus at most 8 slots per class, which may keep that
  many slabs from going back to the PMM. Dedicated caches (`SLAB_CACHE`) stay on their lock.
- **Locking.** One spinlock per cache (`spinlock_acquire_save`), taken before the PMM lock.
- Network packets do not use the heap: drivers receive into their DMA rings and the stack works on static frames.
- **No fixed object pools** for AF_UNIX sockets (endpoint from the 1008-byte class + a one-page receive ring, on a list
  for path lookup) and `/dev/shm` objects: they are allocated per object. NT handle tables are per process, allocated
  on the first open and grown by doubling (see [kernel-hardening.md](kernel-hardening.md#nt-and-mach-personalities-sec-4)).

## User memory: copy-on-write and the page cache

User address spaces live in `kernel/compatibility/linux/memory/address_space.c`; pages are mapped on the first fault (demand paging). Two
software bits in each PTE say what the mapping owns: `VMM_OWNED_PAGE` (the PTE holds one PMM reference, dropped on
unmap) and `PTE_COPY_ON_WRITE` (the page is shared read-only; a write gets a private copy). The PE and Mach-O loaders
map their pages owned too, so `vmm_release_user_pagemap` frees the user half of any personality's page map.

- **fork** shares every private page: one more reference, both PTEs read-only + copy-on-write, one TLB flush. A
  write fault copies the page, unless the faulting space holds the only reference, then the PTE just becomes writable.
  The leak-test boot (3 × 200 stress rounds) dropped from about 127 s to 47 s.
- **Private file mappings** map a page that lies wholly inside the file data straight from `vnode_ops.read_page`,
  read-only and copy-on-write: boot modules (glibc in `/lib`, no reference needed, they live forever), ramfs pages, or
  the page cache for ext4 and FAT. So each library page exists once however many processes map it. The partial last
  page of a segment (file data followed by zeroed `.bss`) is still a private copy.
- **Page cache** (`kernel/vfs/cache/page_cache.c`): each vnode indexes its cached pages with a radix tree of 64-slot
  nodes and a present bitmap per node (like Linux's xarray). A file with only page 0 cached needs no node, and the
  tree shrinks when its upper levels hold only slot 0. Lookup costs O(tree height); truncate and eviction visit only
  the cached pages inside the range (`tree_next` finds the next one by bitmap). Dirty pages sit on a global list for
  `sync` and on the vnode's own list for `fsync`/`msync`. Pages sit on an inactive and an active LRU list (see
  "Reclaim").
  `page_cache_read_page` returns the page with a reference for the mapping; a miss reads the page with `vfs_read`
  outside the lock. `vfs_write` copies the written bytes into cached pages, so private mappings that have not copied
  a page yet see the new data (as on Linux); `vfs_truncate` drops the pages past the new end. A filesystem drops a
  vnode's pages when it frees the vnode, so a vnode pointer is a stable key while pages are cached.
- **Shared file pages:** `page_cache_shared_page` hands the same pages to `MAP_SHARED` mappings of ext4, FAT and
  exFAT files. `vfs_read` copies shared-mapped pages over what the disk returned. The PTE dirty bit goes to the page
  cache (`page_cache_mark_dirty`) at `munmap`, exit and `msync`; dirty pages sit on a list and `page_cache_write_back`
  writes them at `msync(MS_SYNC)`, `fsync`, `sync` and when the vnode is freed
  ([filesystems.md](filesystems.md#durability-and-corrupt-disks)).
- `MemAvailable` = free + cached pages, `Cached` = page-cache pages, `Active(file)`/`Inactive(file)` the two lists.

Not done yet (backlog S6): `read`/`write` served from the cache (they still go to the disk and only keep the cache
current), a metadata buffer cache, readahead and a writeback thread.

## Reclaim

`kernel/mm/reclaim/reclaim.c` (MEM-3), like Linux kswapd with direct reclaim:
- **Watermarks:** *min* = sqrt(16 × RAM in kB) kB (Linux `min_free_kbytes`, 128 kB to 256 MiB), *low* and *high*
  0.1 % of RAM (at least min/4) apart above it; the boot log prints them (`[MEM] watermarks: …`). One set for all
  RAM, not per zone.
- **Reclaim thread:** `page_allocate_reclaiming` (every user and page-cache page) wakes it below *low*; it sleeps on a
  wait queue otherwise, never polls, and works until *high*. After 16 passes in a row that free nothing it stops
  answering wake-ups until a direct reclaim frees a page again (Linux `kswapd_failures`). Below *min* the allocating
  thread reclaims a batch itself, and an allocation that fails retries after up to 4 direct batches.
- **File pages: split LRU.** A page read in goes to the inactive list; a second use moves it to the active list.
  Reclaim keeps the inactive list at least as long as the active one and frees from its old end; a page a mapping
  still uses goes back to the active list, a dirty one waits for write-back. A file read once never displaces pages in
  use.
- **Mapped and anonymous pages: a clock over the page tables.** There is no reverse map. The Linux personality's
  scanner (`kernel/compatibility/linux/memory/reclaim/memory_reclaim.c`) walks the address spaces one after another from a cursor
  (`address_space_reclaim`); the CPU's accessed bit is the second chance: set means used since the last pass (cleared,
  no TLB flush needed on x86), clear means cold. These two generations are the active/inactive split for anonymous
  pages, as in MGLRU's page-table walk. Cold `MADV_FREE` pages that are still clean are freed; cold mapped file pages
  are unmapped (the dirty bit goes to the page cache) so the file LRU can free them. Regions with nothing to take are
  skipped without counting against the scan budget: locked and device memory, and shared file mappings nothing writes
  back (ramfs, memfd: Wayland `wl_shm` buffers; there is no shmem swap). Cold private pages go to swap (see [Swap](#swap)).
- **Scan budget:** a pass looks at most 16 present PTEs per page it wants (16 × more for a cgroup), so an
  allocation reaches the OOM killer after a direct batch that frees nothing; pages that can never go must not use up
  that budget. A larger budget per failing batch (Linux scan priority) kept the step 9 OOM check from ever reaching
  the kill (the guest stalled under pressure), so a failing batch is not retried with more.
- **Balance:** a batch of 32 pages is split between file and anonymous pages in the ratio
  (200 − `vm.swappiness`) : `vm.swappiness` (default 60, `/proc/sys/vm/swappiness`), but while the inactive file list
  holds 4 batches or more only file pages are taken (Linux `cache_trim_mode`).
- **cgroup hook:** the memory controller charges in `page_allocate_reclaiming` and scopes the scanner to a cgroup's
  processes ([Memory cgroups](#memory-cgroups)).
- **Locking (KLOCK-1 stage 8):** reclaim never takes the kernel lock; the reclaim thread starts without it (`kernel_thread_start_lock_free`).
  Several direct reclaimers and the thread scan at once. The scanner walks the processes by ascending PID from an
  atomic cursor (`linux_process_after`); each step takes the process lock (after the cgroup lock for a cgroup's
  reclaim, which reads `process->cgroup`), takes a reference to the next address space in scope
  (`linux_process_address_space_hold`) and drops both locks before it scans the space with a try-lock. execve and exit
  replace `process->address_space` under the process lock (`address_space_swap` in execve, `address_space_detach` at exit), and the space's
  reference count is atomic, so a scanned space outlives its process until the walk lets it go. The page cache has its
  spinlock; write-back takes each file's filesystem lock itself (`vfs_operation_begin`). An allocation may reclaim
  under an address-space, VFS or volume lock, so reclaim may take only the locks ranked after those (scheduler.md,
  "Lock order").

## Out of memory

MEM-4, like Linux:
- **Overcommit** (`kernel/mm/reclaim/overcommit.c`): private writable mappings (anonymous or private file, not
  `MAP_NORESERVE`) are *committed*: the region's `committed` flag (Linux `VM_ACCOUNT`) adds its size to the
  space's `committed_bytes` and to `Committed_AS` through the same accounting wrappers as `total_bytes`, so map,
  unmap, split, `mremap`, stack growth, fork (each mapping charged for the child) and exit keep it exact.
  `mprotect` charges a mapping when it becomes writable and keeps the charge when write access goes away.
  `/proc/sys/vm/overcommit_memory` picks the policy: 0 (default, heuristic) refuses only one request larger than RAM
  plus swap, 1 allows everything, 2 keeps `Committed_AS` under `CommitLimit` = swap + RAM × `overcommit_ratio` %
  (`/proc/sys/vm/overcommit_ratio`, default 50) and ignores `MAP_NORESERVE`. Both values are in `/proc/meminfo`.
- **OOM killer** (`kernel/compatibility/linux/memory/reclaim/out_of_memory.c`): when an allocation still fails after direct reclaim,
  `page_allocate_reclaiming` calls the handler (up to 4 times). It chooses and kills under the cgroup lock (scope,
  `memory.oom.group`, events) and the process lock (the table, the address-space pointers it scores), one victim at a
  time: allocations that fail meanwhile wait for the same victim, like Linux's `oom_lock`. It picks the process with the highest badness
  (resident + swapped + page-table pages, plus `oom_score_adj` per mille of RAM; -1000 is never chosen), sends it
  SIGKILL, logs `[OOM] Out of memory: killed process <pid> (<name>) …` and waits (at most 1 s, on a wait queue)
  until the victim's address space is released, then the allocation retries. The victim's own failing fault does not
  wait: it returns to user mode and dies by the pending SIGKILL. `/proc/self/oom_score` (0..2000) and
  `/proc/self/oom_score_adj` (-1000..1000; lowering it needs root, Linux `CAP_SYS_RESOURCE`) are per process and
  inherited by fork. The kernel starts the compositor and the setup wizard with -1000, so an app launcher must
  give the apps it starts 0 again. `/proc/vmstat` counts the victims (`oom_kill`, as Linux) and `memory.events` counts them per cgroup ([Memory cgroups](#memory-cgroups)); the desktop notification that names the killed app is MEM-8 (it needs the compositor).
- **Pressure stall information** (`kernel/mm/reclaim/pressure.c`): direct reclaim and waiting for an OOM victim are memory
  stalls. *some* is time with at least one stalled thread, *full* time in which no other thread was running or ready
  (sampled when a stall starts or ends). `/proc/pressure/memory` shows `avg10`, `avg60`, `avg300` (Linux decay
  factors, 2 s periods computed lazily at the next stall or read, so an idle system does no PSI work) and `total`
  in µs. Writing `some|full <threshold µs> <window µs>` (window 500 ms to 10 s) to an open file makes it a trigger:
  `poll` reports `POLLPRI` once the stall grew by the threshold within one window, at most once per window. Triggers
  are checked when a stall ends, not by a timer; at most 32 exist at once.

## Memory cgroups

The cgroup v2 memory controller (`kernel/compatibility/linux/cgroup/controllers/cgroup_memory.c`, files in [linux-abi.md](linux-abi.md#cgroup-v2)) charges
every user and page-cache page to the cgroup of the process that allocated it.
- **Charging:** `page_allocate_reclaiming` first asks the owner hook (`kernel/mm/physical/page_owner.c`) to charge the calling
  process's cgroup; the PMM records the owner id (4 bytes per frame, `page_frame_t.owner`) and `pmm_free` hands the
  charge back after the PMM lock is dropped. The owner id maps to the cgroup through an `id_table`, so freeing a page
  in any context needs no cgroup pointer. Kernel memory (heap, page tables, slabs) and the root cgroup are not charged;
  tag `MEMORY_TAG_FILESYSTEM` counts as `file`, everything else as `anon` in `memory.stat`. Counters are atomics and
  include the descendants; a cgroup that is removed while pages are still charged stays "dying" (its parent keeps counting
  them) and is freed by the kernel services thread (`KERNEL_SERVICE_CGROUP`) when the last one is gone.
- **`memory.max`:** the charge walks from the cgroup up and stops at the first level over its limit. Then the charging
  thread reclaims inside that cgroup (`reclaim_group`, passes of 32 pages over the cgroup's own pages only) and, when
  nothing is freed, counts `oom` and runs the OOM killer for the cgroup (`linux_out_of_memory_group`): the victim is the
  highest badness among the processes in that subtree, `memory.oom.group` takes the whole group with it, and
  `oom_kill` is counted in the victim's cgroup and every ancestor. If even that fails the allocation fails
  (`ENOMEM`/`SIGSEGV` as at the system limit). Writing a lower `memory.max` reclaims down to it first and kills only
  what stays above it, like Linux.
- **`memory.high`:** charges above it never fail. Every 64 of them reclaim the overage, and what reclaim cannot remove
  puts the process to sleep for (overage per mille)² of a second, at most 2 s (Linux `mem_cgroup_handle_over_high`),
  counted as a memory stall (PSI); `high` is counted in `memory.events`.
- **`memory.min` / `memory.low`:** each cgroup's protection is `min(usage, setting)`, scaled down by sibling proportion
  when the siblings together claim more than the parent keeps (Linux `effective_protection`, summed per parent in
  `children_min`/`children_low`). Reclaim for a scope skips protected pages in two passes: first both settings are
  honoured, and only when that frees nothing and skipped pages, `memory.low` is breached (counted as `low`);
  `memory.min` is never breached. Pages above the protection of a protected cgroup are taken in proportion to the
  overage. Without any protection set a global counter makes the check a no-op.
- **Scoped reclaim:** `reclaim_scope_t` carries the cgroup being reclaimed for and the pass. The address-space scanner
  skips processes outside the cgroup's subtree and the page cache and PTE walks skip pages the owner hook refuses.
  The page cache has no per-cgroup LRU: a scoped scan walks the whole inactive list (gap, see backlog CGROUP-2).
- **Swap:** every swap slot records its owner (per-cluster owner array next to the use counts); `memory.swap.max`
  refuses a swap-out with `fail`/`max` counted in `memory.swap.events`, `memory.swap.current` follows the slots.
- **Events:** `memory.events` (`low high max oom oom_kill`) is hierarchical, notifies pollers and inotify like
  `cgroup.events`; `/proc/vmstat oom_kill` counts every victim.

## Swap

MEM-5, the Linux design and on-disk format (`kernel/mm/reclaim/swap/swap.c`, `zram.c`, `swap_disk.c`):
- **Swap entries in PTEs:** a swapped-out page's PTE is not present and holds marker bit 11, the area (bits 1-5, up
  to 32 areas) and the slot (from bit 12). The page-table walker visits such entries only when a walk asks for them
  (`non_present`): unmap, `MADV_DONTNEED` and exit free the slot, `mremap` moves the entry, fork gives the child a
  second reference to the slot, `/proc/self/status` counts them as `VmSwap`. A fault on one swaps the page in as a
  private page of that PTE (after fork each side gets its own copy) and drops one slot reference.
- **Swap-out** is part of the page-table clock ([Reclaim](#reclaim)): a cold page that only one PTE holds (private
  anonymous memory or a copied page of a private file mapping, not locked) gets a slot, goes into the swap cache
  (one reference) and its PTE becomes the swap entry. After the batch's TLB flush, when no CPU can write the page any
  more, it is written and leaves the cache, which frees it. A fault before or during the write finds it in the cache:
  the only reference takes the page, a page under a write is copied. A failed write keeps the page in the cache.
- **Swap cache:** a hash of entries; besides pages under swap-out it keeps up to 256 clean readahead pages (oldest
  first out). A disk fault reads the following used slots of the same cluster with it (up to 8 pages, one request),
  unless free memory is below the low watermark.
- **Slots:** clusters of 256 slots; each CPU fills its own cluster in order (sequential writes), then takes a partial
  or free cluster from the area's lists, O(1). Per-slot reference counts (and backend state) exist only for clusters
  in use. Areas are used by priority, highest first; equal priorities take turns (striping). An area without a
  priority gets -2, -3, … like Linux.
- **zram:** `/dev/zram0` is added at boot with half of RAM as its size and priority 100 (systemd zram-generator
  defaults). Pages are compressed with LZ4 (`kernel/lib/compression/lz4.c`) into heap allocations; a page that does not shrink
  below 3 KiB is stored as it is. zstd is MEM-9.
- **Disk swap:** `swapon(2)` takes a block device with a `mkswap` header (`SWAPSPACE2`, version 1, `last_page`, the
  bad-page list, which is never used), so a Linux swap partition works. The device is marked in use. Every page is
  encrypted with ChaCha20 under a key made at boot from the kernel random generator; the nonce is a write counter
  stored per slot, so no keystream is reused (no authentication, like dm-crypt plain mode). Discard (TRIM) of freed
  slots is MEM-10 (the block layer part is done, see [drivers/storage.md](../drivers/storage.md); `SWAP_FLAG_DISCARD` is not); swap files are MEM-6. Only root may call `swapon`/`swapoff`; `SWAP_FLAG_PREFER` sets the priority.
- **Swap lock:** one sleeping lock (`swap_lock`) covers the areas, the slot clusters and counts and the swap cache.
  zram never sleeps, so its compression runs under the lock (one compression buffer serves everyone); a disk read or
  write drops the lock across the block I/O. A read keeps a reference on each slot it reads (readahead included),
  so the cluster and its per-slot nonce stay while it sleeps; a page under a write stays in the cache, because
  `swap_free` then only marks it. The lock comes after the address-space lock: unmap, `MADV_DONTNEED`, `mremap` and
  fork call into swap with the space held.
- **Claims:** a swap area claims its block device (`block_device_claim`), as a mount does, so `swapon` of a mounted
  device and `mount` of a swap partition both get `EBUSY`; the claim goes back when the area is destroyed. Two disks
  take their nonces from one atomic write counter.
- **swapoff** stops allocation from the area, swaps its pages back in process by process (holding each address
  space across the sleeps) and frees the area once no entry and no write in flight refers to it (up to 4 passes,
  else `EBUSY` and the area is active again).
- **Accounting:** `/proc/swaps` lists the areas; `SwapTotal`, `SwapFree` and `SwapCached` are in `/proc/meminfo`;
  swap counts in `CommitLimit`, in the heuristic overcommit check and in the OOM badness scale. Waiting for a swap-in
  read is a memory stall (PSI).
- **Risk:** a disk area does not survive hot-unplug of its device (its pages are lost); the block layer has no unplug
  notification for it yet.

## User address spaces: region tree and range operations

A process's regions (`memory_region_t`, Linux's VMAs) live in a **range tree** (`kernel/lib/data_structures/range_tree.c`): an AVL
tree (`kernel/lib/data_structures/balanced_tree.c`, shared with the scheduler) ordered by start address, each node augmented with the
largest free gap in its subtree, like Linux's VMA tree before the maple tree. The nodes are also linked in address
order, so walking a range costs O(log n + regions in it).
- **Lookup** (page fault, `address_space_find`): O(log n).
- **Free range search** (non-fixed mmap, mremap moves): the highest gap below the layout's mmap top that fits, top-down
  like Linux. Subtrees whose largest gap is too small are skipped whole, so the search is O(log n). A hint is used only
  when it lies in user space without wrapping and is free.
- **Merging** (Linux `vma_merge`): after mmap, mprotect and mremap, neighbours with the same kind, protection and
  flags that map the same backing contiguously (same vnode and consecutive file offsets, consecutive device memory, or
  both anonymous) become one region, so `brk` steps and glibc's mprotect patterns do not grow the tree.
- **Splitting** moves the backing with the upper half: file offset, file bytes and `device_physical`.

**Page-table range walker.** `vmm_walk_range` visits the present PTEs of a range and skips an absent PML4, PDPT or PD
entry in one step, so unmap, mprotect, msync, `MADV_DONTNEED`, mremap, fork and exit cost O(present page tables), not
O(range size). A Wine-style 1 TiB `PROT_NONE` reservation adds nothing measurable to fork and exit (the ABI test
checks under 1 ms).

**TLB gather** (Linux `mmu_gather`). Range operations clear PTEs into a gather: it records the span of changed
addresses and up to 32 pages to free. A flush is one shootdown of the span (`tlb_shootdown_range`; every CPU flushes
everything above 33 pages, Linux's `tlb_single_page_flush_ceiling`), and the pages are freed only after it, so no CPU
can write through a stale TLB entry into a page that has been reused. Removed regions (and their vnode references) are
freed after the flush too. Single-page changes on a fault use a one-page range.

**mremap** moves the region and its PTEs (Linux `move_page_tables`): pages are never copied, a `PROT_NONE` source works,
and shared, file and device mappings keep their kind. A region grows in place when the space after it is free,
`MREMAP_FIXED` unmaps the destination first, and `old_length == 0` makes a second mapping of shared pages. Device
mappings cannot grow (Linux `VM_DONTEXPAND`).

**Protection checks.** `address_space_write` (the kernel writing into a space that need not be active: `execve` stack,
`CLONE_CHILD_SETTID`) only writes pages that are present and writable or that the fault path makes writable, so it
obeys `PROT_WRITE`. A shared mapping of a file opened without write access is marked `write_denied` (Linux without
`VM_MAYWRITE`), and `mprotect(PROT_WRITE)` on it fails with `EACCES`.

## Address-space lock
Each address space has a sleeping reader-writer lock (`address_space_t.lock`, `kernel/lib/locks/read_write_lock.h`, like
Linux's `mmap_lock`). A waiting writer keeps new readers out, so a stream of faults cannot starve `munmap`.

| Holder | Mode | Why |
|--------|------|-----|
| Page faults (user and `copy_to_user`), swap-in, `swapoff` | shared | they only fill or change PTEs |
| Reclaim | shared, try-lock only | the allocating thread may hold the lock of the space reclaim reaches; a busy space is skipped; a reference keeps the space. The space the reclaiming thread's own fault holds is scanned under that lock (`space_faulting`), else a waiting `munmap` or `mlock` would keep a cgroup at `memory.max` from swapping its only process |
| `mmap`, `munmap`, `mprotect`, `mremap`, `madvise`, `mlock`, `msync`, fork (the parent), stack growth | exclusive | they change the region tree or turn pages copy-on-write |
| `address_space_write` and `_read` (execve stack, `CLONE_CHILD_SETTID`, `/proc/<pid>/cmdline`), pinning | exclusive | the kernel copies through a PTE it read itself |
| A cgroup move (`process_migrate`) | exclusive | faults charge `process->cgroup` without the kernel lock |

Rules under the shared lock:
- **A PTE changes only by compare-and-swap** from the value just read (`pte_replace`): a fault that fills a page,
  breaks copy-on-write or swaps a page in, and reclaim that unmaps, frees or swaps one out. The loser undoes its work
  (frees its page, gives the swap slot back) and the instruction runs again. Page tables are linked by
  compare-and-swap too (`vmm.c`) and freed only with the whole page map; a fault that finds no page for a new
  table fails like one without memory (`vmm_try_create_pte`) instead of stopping the kernel.
- **No page fault takes the kernel lock** (`address_space_handle_fault`): anonymous pages, copy-on-write breaks,
  device memory, stale TLB entries, file pages, swap entries and low memory all resolve under the shared space lock,
  and may sleep there (reclaim, the OOM killer, `memory.high` throttling, swap-in, file reads). A file read takes its
  filesystem's own lock, the kernel lock for a disk filesystem that is not `lock_free` yet. A fault below every region
  may grow a stack and so takes the space exclusively. A user page fault enables interrupts first, because a TLB
  shootdown waits for the other CPUs, and takes the kernel lock only to send SIGSEGV or to run return work.
- **With interrupts off** (`address_space_fault_without_waiting`, a kernel copy under a spinlock): the lock is only
  try-locked and pages come from `page_allocate_without_waiting` (no reclaim, no sleep, a cgroup charge that never
  reclaims or throttles); a file, swap or low-memory fault fails with `-EFAULT`.
- **The memory calls** `mmap`, `munmap`, `mprotect`, `brk`, `mremap` and `madvise` run without the kernel lock: the
  exclusive space lock is enough (scheduler.md, stage 4b). A file mapping takes its descriptor with
  `fd_get_call_reference`, so a driver's `mmap_phys` or `mmap_redirect` still runs under the kernel lock. Swap slots
  they free go through the swap lock. `mlock`, `mlock2`, `munlock`, `mlockall`, `munlockall` and `msync` are
  lock-free too: populating faults pages in like a fault, `msync` writes back through `vfs_sync`.
- **Writable shared mappings and seals:** `vnode->writable_mappings` is atomic, as Linux `i_mmap_writable` is.
  `address_space_map` claims one count before it takes the space lock (`vnode_writable_mapping_claim` fails with
  `EPERM` once the count is negative). Region copies from splits and fork add to a count that is already positive.
  `F_SEAL_WRITE` sets the count from 0 to -1 (`vnode_writable_mappings_deny`), else `EBUSY`, so a seal and a writable
  mapping never exist together.
- Region lookups outside `address_space.c` hold the space shared (`/proc/<pid>/maps`, futex keys, the `msync` write
  back loop). Every change to the tree holds it exclusively. Page-table walks that only count (`address_space_usage`
  for the OOM score) take no space lock: they read PTEs once, tables are never freed while the space lives, and the
  OOM killer holds the process lock, which keeps the space attached.

## Limits

Each Linux process keeps its 16 rlimits (`prlimit64`, inherited by fork, kept across execve; raising a hard limit
needs uid 0). The memory ones are copied into the address space (`address_space_limits_t`) whenever they change.
The space keeps `total_bytes` (Linux `total_vm`) and `data_bytes` (`data_vm`: private writable mappings that are not
stacks) exact, because every tree change goes through `region_link`, `region_unlink` and `region_set_bounds`.
- `RLIMIT_AS`: mmap, mremap growth and stack growth fail with `ENOMEM` (a `MAP_FIXED` replacement does not count the
  replaced bytes twice).
- `RLIMIT_DATA`: the same for data mappings, `brk`, and `mprotect` that makes a private mapping writable.
- `RLIMIT_STACK`: the size a grows-down region may reach on a fault; `RLIM_INFINITY` is allowed.
- `RLIMIT_MEMLOCK`: `mlock`, `mlock2` and `mlockall` fail with `ENOMEM` past it and `EPERM` when it is 0; uid 0
  is exempt (Linux `CAP_IPC_LOCK`).

## Giving memory back

- **`brk` shrink** and **`MADV_DONTNEED`** unmap the pages of every region kind at once (private memory reads back
  as zeros or file data, shared memory keeps its pages), so glibc `malloc_trim` lowers `VmRSS`.
- **`MADV_FREE`** (private anonymous, unlocked mappings; `EINVAL` otherwise): pages that only this space holds get
  their dirty bit cleared and the ignored PTE bit 52 (`PTE_LAZY_FREE`) set. Reclaim frees such a page while it is
  still clean; a write sets the dirty bit again and the page stays. Without memory pressure nothing happens.
- **`mlock`** marks regions `locked` (they do not merge with unlocked neighbours) and faults the pages in, with a
  write for private writable mappings so copy-on-write is resolved; `MLOCK_ONFAULT` and `MCL_ONFAULT` skip that.
  `mlockall(MCL_FUTURE)` locks new mappings (without faulting them in). Locked pages are never reclaimed. fork does
  not inherit locks. `/proc/self/status` shows `VmSize`, `VmLck`, `VmRSS` (a page-table walk), `VmData`, `VmPTE` and
  `VmSwap` (`kernel/compatibility/linux/process/proc/process_files.c`).

## Accounting

Every page and every heap allocation is charged to a **subsystem tag** (`memory_tag_t`): kernel, memory, scheduler,
linux, windows, macos, filesystem, network, graphics, drivers, linux_compatibility, linux_pages, connection_tracking (the conntrack table: up to 8192 entries that expire by timer, up to 120 s, so the leak test checks its bound instead of counting it). Callers do not pass the tag:
`kmalloc(size)`, `pmm_alloc()`, `pmm_alloc_contiguous(n)` and `dma_allocate(n, limit, buffer)` are macros that add
`MEMORY_TAG`, and the Makefile defines `MEMORY_TAG` for every kernel object from its directory (for example
`kernel/compatibility/linux/*.o` → `MEMORY_TAG_LINUX`, `kernel/drivers/network/*.o` → `MEMORY_TAG_NETWORK`). A file that allocates on behalf of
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

## Planned: separation, process layout, reclaim and swap (owner, 2026-12-13)

Design for the backlog tickets MEM-1..MEM-7 ([backlog.md](../backlog.md#memory-ram-stack-heap-and-swap-owner-2026-12-13)).
It follows Linux, so unmodified glibc, Wine and games behave the same. Rule: free RAM is used as cache, but idle
cost stays low and the desktop never freezes under memory pressure.

### What is kept apart

| Boundary | Rule |
|----------|------|
| Kernel / user | Kernel in the upper half, user space `0`–`0x7FFFFFFFF000`. SMEP/SMAP, user access only through the copy helpers ([kernel-hardening.md](kernel-hardening.md)); KPTI with SEC-10 |
| Process / process | Own page tables per process. Pages are shared only on purpose: copy-on-write after `fork`, file mappings, `/dev/shm`, memfd, GEM buffers |
| Pageable / pinned | Kernel memory (heap, page tables, kernel stacks, DMA buffers) is never swapped. User anonymous pages can be swapped; clean file pages are dropped and read again; `mlock` pins user pages (limited by `RLIMIT_MEMLOCK`) |
| Executable / writable | W^X everywhere: stacks and heap are NX; code is read-only |

### Process address-space layout (Linux x86_64)

From low to high addresses, every base randomized by ASLR (SEC-6):
1. **Guard:** nothing below `mmap_min_addr` (64 KiB), so a NULL dereference faults.
2. **Program:** text, rodata, data, bss of the ELF (or the PE image under Wine).
3. **Heap (`brk`):** grows up from just after bss. glibc `malloc` serves small blocks from it; blocks ≥128 KiB come
   from `mmap` and go back to the kernel on `free`. `RLIMIT_DATA` caps it.
4. **mmap area:** grows top-down below the stack: shared libraries, large `malloc` blocks, file mappings,
   **thread stacks** (glibc maps each with a guard page, 8 MiB default from `RLIMIT_STACK`).
5. **Main stack:** at the top, grows down on fault up to `RLIMIT_STACK` (8 MiB default, `ulimit -s` changes it,
   `unlimited` allowed). A **stack guard gap** of 256 pages (1 MiB, Linux `stack_guard_gap`) keeps other mappings
   away from it, so a stack overflow is a SIGSEGV, not a silent write into a library. Done (MEM-1): the region tree
   keeps `guard_below` bytes under every grows-down region out of the gap search, an mmap hint inside the gap is
   not used (`MAP_FIXED` still is), and the stack does not grow within the gap of an accessible mapping below it.
6. **vDSO / vvar:** fast `clock_gettime` without a syscall.

The kernel does not manage the user heap: it gives pages with `brk`/`mmap` and takes them back with `munmap`,
`MADV_DONTNEED` (zero on next touch) and `MADV_FREE` (taken back lazily, only under pressure). Pages are allocated on
first touch, never at `mmap` time.

### How the system uses RAM

- **Watermarks and the reclaim thread:** done, see [Reclaim](#reclaim).
- **Reclaim order:** clean page-cache pages → dirty file pages after writeback → anonymous pages to zram → anonymous
  pages to disk swap, balanced by `vm.swappiness`; done, see [Reclaim](#reclaim) and [Swap](#swap).
- **Overcommit, OOM killer, pressure information:** done, see [Out of memory](#out-of-memory). Planned on top: a
  userspace low-memory service woken by PSI triggers before the OOM killer is needed (like systemd-oomd), and the
  notification naming the closed app (MEM-8).
- **Limits per app and per user:** cgroup v2 memory controller (`memory.max`, `memory.high`, `memory.swap.max`), used by
  the Business edition (ENT) and by the game layer to keep background apps small while a game runs.
- **Huge pages:** transparent huge pages in `madvise` mode, so games and Wine get 2 MiB pages (fewer TLB misses)
  without extra RAM for everyone else.

### Virtual memory: swap per drive

The swap core, zram and swap partitions are done ([Swap](#swap)). Still planned:

- **zstd** for zram (MEM-9) and **swap files** on ext4 (MEM-6; files need a fixed block map; not on FAT, exFAT or
  NTFS).
- **Per-drive setting** (Windows "Virtual memory" dialog, see [ui-design.md](../desktop/ui-design.md)): each internal drive gets
  *No swap* / *System managed* / *Custom size* (initial and maximum in MiB) and a priority. The default is
  *System managed* on the system drive and *No swap* elsewhere. Removable USB drives cannot hold swap. Changing it needs
  administrator rights (ENT roles).
- **System managed** = a userspace service creates a swap file (start: min(RAM, 4 GiB)), adds another file when
  `Committed_AS` nears `CommitLimit` or PSI reports swap pressure, and removes the extra files once they are empty. It is
  woken by PSI triggers, never by a timer.
- **Hibernation** (later, GAP-3) will need a persistent swap key and swap ≥ RAM.
- **Discard (TRIM)** of freed slots on SSDs in batches (MEM-10).
