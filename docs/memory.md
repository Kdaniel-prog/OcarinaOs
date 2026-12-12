# Memory management

Kernel memory lives in `kernel/mm/`. User address spaces (regions, page faults, `fork`) live in
`kernel/linux/address_space.c` and are described in [linux-abi.md](linux-abi.md#memory).

| File | What |
|------|------|
| `pmm.c/h` | Physical page allocator (4 KiB pages), per-tag page counters |
| `heap.c/h` | Kernel heap (`kmalloc`/`kfree`), per-tag byte counters, debug red zones |
| `vmm.c/h` | Page tables, HHDM helpers, MMIO window |
| `dma.c/h` | Zeroed, physically contiguous DMA buffers on top of the PMM |
| `memory_tag.h` | Subsystem tags used for accounting |
| `memory_report.c/h` | `/proc/meminfo`, `/proc/memory_tags` and the `[MEM]` boot log |

## Accounting

Every page and every heap allocation is charged to a **subsystem tag** (`memory_tag_t`): kernel, memory, scheduler,
linux, windows, macos, filesystem, network, graphics, drivers, linux_compatibility. Callers do not pass the tag:
`kmalloc(size)`, `pmm_alloc()`, `pmm_alloc_contiguous(n)` and `dma_allocate(n, buffer)` are macros that add
`MEMORY_TAG`, and the Makefile defines `MEMORY_TAG` for every kernel object from its directory (for example
`kernel/linux/*.o` → `MEMORY_TAG_LINUX`, `hal/net/*.o` → `MEMORY_TAG_NETWORK`). A file that allocates on behalf of
another subsystem can call `heap_allocate(size, tag)` or `pmm_allocate_page(tag)` directly. The PMM stores the tag of
each page next to the page bitmap, the heap stores it in the block header, so a free decrements the right counter.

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
