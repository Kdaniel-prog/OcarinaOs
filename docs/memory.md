# Memory management

Kernel memory lives in `kernel/mm/`. User address spaces (regions, page faults, `fork`) live in
`kernel/linux/address_space.c` and are described in [linux-abi.md](linux-abi.md#memory).

| File | What |
|------|------|
| `pmm.c/h` | Physical page allocator: binary buddy system, page reference counts, per-tag page counters |
| `heap.c/h` | Kernel heap (`kmalloc`/`kfree`), per-tag byte counters, debug red zones |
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
**No per-CPU page caches yet:** threads and interrupt handlers run on the bootstrap CPU only, so a per-CPU cache would
only hold pages back. Add them (a small array of order-0 pages per CPU, refilled and drained in batches) together with
SMP scheduling (backlog S1).

## Accounting

Every page and every heap allocation is charged to a **subsystem tag** (`memory_tag_t`): kernel, memory, scheduler,
linux, windows, macos, filesystem, network, graphics, drivers, linux_compatibility. Callers do not pass the tag:
`kmalloc(size)`, `pmm_alloc()`, `pmm_alloc_contiguous(n)` and `dma_allocate(n, buffer)` are macros that add
`MEMORY_TAG`, and the Makefile defines `MEMORY_TAG` for every kernel object from its directory (for example
`kernel/linux/*.o` → `MEMORY_TAG_LINUX`, `hal/net/*.o` → `MEMORY_TAG_NETWORK`). A file that allocates on behalf of
another subsystem can call `heap_allocate(size, tag)` or `pmm_allocate_page(tag)` directly. The PMM stores the tag of
each page in its page frame entry, the heap stores it in the block header, so a free decrements the right counter.

The counters are visible in three places:

- `/proc/meminfo`, Linux format (`Key:` padded to 16 columns, value right-aligned in 8, then ` kB`). `MemTotal` is
  the usable RAM the PMM manages, `MemFree` the free pages, `MemAvailable` the free pages plus reclaimable caches.
  `Slab`/`SUnreclaim` report the heap bytes in use. Tools such as `free` and glibc's `sysinfo` users read it.
- `/proc/memory_tags` (OcarinaOs only): one line per tag with its pages and heap bytes, then a `total` line.
- The serial log: `kmain` prints `[MEM] free … kB of … kB, heap … bytes in use` and one `[MEM]` line per tag after
  `All subsystems ready`.

## Heap debugging

`make KERNEL_DEBUG_HEAP=1` (off by default, `HEAP_DEBUG` in the code) turns on:

- **Red zones:** 16 bytes before and after every allocation, filled with `0xFD` and checked by `kfree`.
- **Poison on free:** freed blocks are filled with `0x6B`, so a use after free reads an obvious pattern.
- **Double-free and bad-pointer detection:** `kfree` of a freed block or of a pointer without the block magic prints
  `[HEAP] PANIC: …` with the address and halts. Without the debug option the same check prints `[HEAP] error: …` and
  ignores the call.
