# Linux driver compatibility layer (phase H7)

OcarinaOs runs **unmodified Linux kernel drivers** through a shim. The shim implements the Linux in-kernel API on top of
OcarinaOs kernel services, in the same way FreeBSD's LinuxKPI does. This is how real GPUs (amdgpu, i915/xe, NVIDIA open
modules) and Wi-Fi (iwlwifi, rtw88/rtw89, mt76) will work. Writing those drivers from scratch is not realistic.

Status (stage 1, moved to Linux 6.18 on 2026-12-12): the shim lives in `kernel/driver_compatibility/linux/`. It is compiled
against **Linux's own headers**, not re-declared copies. Linux 6.18's virtio core, virtio-pci (modern) and virtio-rng,
plus the library code they need (`lib/idr.c`, `lib/xarray.c`, `lib/radix-tree.c`, `lib/scatterlist.c`, `lib/bitmap.c`,
`lib/find_bit.c`, `lib/hweight.c`, `lib/refcount.c`, `lib/iomap.c`, `drivers/pci/iomap.c`), compile unmodified. They probe a
QEMU `virtio-rng-pci` device and read random bytes through a virtqueue. The proof runs in smoke step 7 (`make test`,
after `make linux-compatibility-fetch`).

## GPU driver infrastructure

The Linux compatibility ISO links Linux 6.18's DRM core (`drm.ko`'s files), the KMS helpers (`drm_kms_helper`),
GEM shmem, drm_exec, GPUVM, drm_buddy, drm_mm, the VMA offset manager, dma-buf with sync_file, DMA fences (array,
chain, unwrap), dma_resv, the DRM scheduler, all of TTM (`drivers/gpu/drm/ttm` without the AGP backend), and two
Linux DRM drivers: `virtio_gpu` (`drivers/gpu/drm/virtio`, GEM shmem) and `bochs` (`drivers/gpu/drm/tiny/bochs.c`,
GEM VRAM helpers on TTM, QEMU's standard VGA `1234:1111`), all unmodified (`upstream/upstream.mk`, GPU-1).

**`ocarina.drm=linux`** (boot parameter; `make linux-compatibility-iso` also writes `ocarina-linux-graphics.iso`
with it set) hands the GPU to Linux: `kmain` does not start the native virtio-gpu driver, devfs makes no
`kernel/drm` nodes, and `pci.c` delegates virtio-gpu (`1af4:1050`) and QEMU's standard VGA (`1234:1111`) to Linux. Upstream `virtio_pci` and
`virtio_gpu` probe it, the DRM core registers minor 0 and the shim's devtmpfs makes `/dev/dri/card0` (`root:video`
0660) and `/dev/dri/renderD128` (`root:render` 0666) for it. Without the parameter `kernel/drm` keeps the GPU
([graphics.md](graphics.md)). Smoke step 7 boots the graphics ISO under UEFI with `-vga virtio`; `drm_test` opens
card0 of Linux's DRM and runs its core KMS path there: connector probe, dumb buffer, `mmap`, `SETCRTC`,
`DIRTYFB`, a page flip with its event, `CLOSEFB` and the restore (`[drm-test] KMS test passed, console restored`).
The plane checks are driver-generic: an overlay plane, when the driver has one, shows a framebuffer through an atomic
commit and keeps it alive after `CLOSEFB`; on virtio-gpu the legacy cursor ioctls upload, move and hide a cursor, and
the cursor plane appears only after `DRM_CLIENT_CAP_CURSOR_PLANE_HOTSPOT` and follows atomic commits. `kernel/drm`'s
own plane layout, formats and vblank timing are checked only on the native driver (Linux's virtio_gpu has no vblank
interrupt). A second boot with `-vga std` runs the same KMS path on Linux's `bochs`, whose dumb buffers live in VRAM
through TTM.

After the initcalls, `graphics/graphics.c` also checks aligned address ranges, buddy blocks, waiting on a DMA
reservation, a CPU completion through a DRM scheduler entity, private GEM objects under drm_exec, and GPUVM reserved
regions and lookups. These checks use ordinary RAM: no hardware ring, no VRAM, no native firmware loading.

TTM (`graphics/graphics_memory.c` self-test): two test devices with `ttm_device_init`, a 16-page range manager whose
"VRAM" is RAM (so every move can be checked byte by byte) and `ttm_bo_move_memcpy`. Objects move from VRAM to system
memory and back through the page pool in cached, write-combined and uncached mode and through the DMA-coherent pool
(`use_dma_alloc`), a fifth object evicts one of four that fill VRAM, and `ttm_device_swapout` copies a populated
object to shmem and brings it back on its next mapping (`[linux] self-test: TTM moved buffers through cached,
write-combined, uncached and DMA-coherent pools, evicted and swapped them`). What TTM needs from the shim:
- `ttm_pool` caching: `set_pages_array_wc`/`uc` flush the caches (see "Write-combining"), `vmap` honours the
  `pgprot`'s memory type, and DMA-coherent pages can be vmapped like shim pages.
- Shrinkers (`memory/shrinker.c`): `shrinker_alloc`/`register`/`free` keep a list; OcarinaOs's system reclaim calls
  `linux_compatibility_shrink` (`reclaim_set_cache_shrinker`) after the page cache, so TTM's pools give pages back under
  memory pressure. A busy Linux lock skips the pass (`linux_compatibility_call_try_enter`): reclaim never waits for
  Linux code that may itself wait for memory.
- `split_page` (`pmm_split_block`), `si_meminfo`, folio locks, `shmem_read_mapping_page_gfp`, `clear_page_*`
  (assembly: `asm/page_64.h` calls them with only `%rax`, `%rcx` and `%rdi` clobbered), `copy_page`, `memset_io`,
  `vmf_insert_pfn_prot`, `drain_workqueue`, `queue_work_node`.
- `shmem_writeout` fails: shim shmem pages have no swap device, so TTM's backup copies stay in RAM (they do leave the
  GPU's pool, which is what `ttm_bo_shrink` needs). Swapping them out to zram is open.

Unmodified Mesa renders on Linux's `virtio_gpu` (smoke step 13 on the graphics ISO): libdrm finds the card through
its `/sys` class devices, virgl draws the OpenGL ES triangle, and Venus draws the Vulkan one with blob resources
mapped from the host-visible region. What is still open for GPU-1 is the default switch
and the deletion of `kernel/drm` ([backlog](../backlog.md)).

### Files and device nodes
Linux DRM, misc devices and Linux sockets are reached through files, so the shim implements the part of the Linux VFS
it needs (`filesystem/file.c`, `filesystem/shmem.c`, `memory/mapping.c`, `system_call/user_access.c`) and the bridge
maps them onto OcarinaOs objects (`kernel_bridge_files.c`):
- **Character devices.** `register_chrdev` regions live in an xarray by major (dynamic majors as in
  `fs/char_dev.c`). `device_add` of a device with a `devt` creates its node through the bridge, named by the class's
  or type's `devnode` (`dri/card0`), as devtmpfs does. A device with a class also becomes a class device of the
  OcarinaOs driver model below the PCI function it sits on (`/sys/class/drm/card0`, `/sys/dev/char/226:0`), so
  libdrm's `drmGetDevices2` finds Linux's cards the way it finds `kernel/drm`'s. Opening the node opens a Linux `struct file` with the region's
  operations (`chrdev_open`), and the bridge wraps it in a vnode. Nodes without a udev rule get devtmpfs's mode 0600.
- **Misc devices.** `misc_register` (`device/misc_device.c`) registers the misc major once with an `open` that hands
  the file the miscdevice's own operations, as `drivers/char/misc.c` does, and makes `/dev/<name>` and
  `/sys/class/misc/<name>`. `/dev/uhid`'s node is marked `kernel_locked`: its reports reach native evdev, which still
  relies on the kernel lock.
- **Device attributes in sysfs.** A class device whose class has `dev_groups` (a backlight, a wiphy) becomes a class
  device too, without a node. `device/attribute.c` collects the visible attributes of the unnamed groups of its class,
  type and device (`is_visible` applied), and the bridge makes one sysfs file per attribute. A read or write retains the
  OcarinaOs device, takes the Linux lock and calls the attribute's `show` (into a page of its own, for `sysfs_emit`) or
  `store` (a NUL-terminated copy). `device_del` clears the file's Linux device under the same lock, so a late reader gets
  `-ENODEV` instead of a freed device. Named groups (subdirectories) are not shown. `sysfs_notify` is Linux's stub
  without `CONFIG_SYSFS`, which fits: native sysfs files never wake `poll`.
- **Pseudo files.** `kern_mount`, `alloc_file_pseudo`, `anon_inode_getfile` (one shared inode) and `dentry_open`
  build `struct file`s with Linux's own reference counting (`file_ref`); the last `fput` runs the driver's `release`,
  then the dentry's `d_release` (dma-buf frees its buffer there) and the inode's `evict_inode`.
- **Descriptors.** `get_unused_fd_flags` reserves a slot in the caller's OcarinaOs table with a placeholder,
  `fd_install` replaces it with an open file of the Linux file's vnode (made on its first descriptor), and `fget`
  returns the Linux file behind a descriptor. So dma-buf and sync_file descriptors pass through `SCM_RIGHTS`, `dup`
  and `close` like any other file. The bridge references the descriptor table for each of these, since a lock-free
  ioctl may race `close_range`'s unshare. The last release of a Linux file's vnode clears its wrapper under the Linux
  lock, so an `fd_install` that finds the wrapper meanwhile revives the vnode instead of using a freed one.
- **read, write, poll, ioctl** go to the file's `file_operations`, without the kernel lock (`lock_free`, which covers `ioctl` too):
  each enters Linux code through `linux_compatibility_call_enter`, which takes the Linux lock. A Linux wait queue that `poll` registered on gets a hook
  entry whose wake function wakes the vnode's OcarinaOs poll queue, so `poll`/`epoll` on a DRM fd sleeps until a
  vblank or flip event arrives. `read` and `write` give the driver the kernel buffer the VFS passes, marked with
  `linux_compatibility_kernel_buffer_enter` so `copy_*_user` uses it directly for the length of the call; drivers with
  only `read_iter`/`write_iter` get a kernel-vector `iov_iter`. `readv` and `writev` make one call of all the vectors.
- **Sockets.** A Linux socket's `struct file` comes from `anon_inode_getfile` too; its last `fput` releases the socket.
- **mmap.** The vnode's `mmap_redirect` calls the driver's `mmap` with a `vm_area_struct` whose addresses are offsets
  (the user address differs per process). `vmf_insert_pfn`, `vm_insert_page` and `remap_pfn_range` record frames in an
  xarray by page index (a whole-area remap is one number); a user page fault asks the area's `fault` handler the first
  time. Areas of a file are in an interval tree, so `unmap_mapping_range` finds them in O(log n).
- **shmem.** `shmem_file_setup` makes a file whose pages are allocated zeroed on first use and kept in its xarray
  page cache, so an untouched GEM object costs no memory.
- **User memory.** `copy_from_user`, `copy_to_user`, `get_user`/`put_user` (the x86 register conventions of
  `getuser.S`/`putuser.S`), `strncpy_from_user` and the `memdup_user` family (`system_call/user_access.c`) go through
  `kernel/mm/virtual/user_memory.h`, so SMAP and fault handling are the kernel's; the Linux lock is dropped around
  them ([bluetooth.md](bluetooth.md#user-memory)).
- **Identity.** A user thread passing through runs as a temporary task with its process id and a `struct pid`, which
  DRM keeps per client; `capable()` asks the caller's OcarinaOs credentials.

## Target Linux version
- **Linux 6.18 LTS**, tag `v6.18` (`LINUX_UPSTREAM_TAG` in `kernel/driver_compatibility/linux/upstream/upstream.mk`).
- The shim follows that version's internal API. Linux has no stable in-kernel API, so one tag is pinned and the whole
  shim moves to a new tag in one step.
- kernel.org maintains 6.18 until at least December 2028 (6.12, the previous target, has the same projected end).
  The next move is to the LTS after 6.18, expected at the end of 2026.

### Why the shim uses upstream headers (changed with the 6.18 move)
- Stage 1 re-declared about 85 Linux headers by hand. Every struct layout had to match what upstream `.c` files
  expected, and mac80211, cfg80211 and the DRM core use thousands of fields and inline helpers.
- Since 6.18 the shim's `.c` files include the real `include/linux/*.h` from the sparse checkout. The struct layouts
  are then right by construction, and the upstream inline helpers (lists, bitops, atomics, refcounts, `container_of`,
  `wait_event`) are used as they are.
- Only one header is replaced: `kernel/driver_compatibility/linux/include/asm/bug.h` (searched before the upstream arch
  directory), so `BUG()` calls the shim instead of trapping on `ud2` with a bug table.
- Upstream library files are built instead of re-implemented when they are self-contained (`lib/xarray.c` replaced the
  shim's own sorted-array xarray and IDA).

### Configuration and generated headers
- `upstream/linux.config` is the Kconfig result the code is built with (Kconfig syntax, everything absent is `n`):
  x86-64, `CONFIG_SMP=n`, `CONFIG_PREEMPT_NONE`, `CONFIG_TINY_RCU`, HZ=100, plus the options x86's Kconfig always
  selects and the headers depend on (`GENERIC_ENTRY`, `HAVE_ARCH_WITHIN_STACK_FRAMES`, `ARCH_HAS_PTE_SPECIAL`, …).
- `upstream/prepare.sh` writes what Kbuild's `make prepare` would generate, without running Kconfig: `autoconf.h`,
  the version headers, `timeconst.h`, the `asm/*.h` wrappers for asm-generic headers, `cpufeaturemasks.h`,
  `unistd_64.h` and `bounds.h` (compiled from `kernel/bounds.c` as Kbuild does). `rq-offsets.h` is a one-line stub:
  only `migrate_disable()` reads it, and Linux code never migrates here.
- The output goes to `third_party/linux/build/`, ignored by git.

### Threads and the Linux lock
- Linux code assumes `CONFIG_SMP=n`: per-CPU data (`current`, `__preempt_count`, the radix-tree preload pool) is one
  plain variable, spinlocks compile to `preempt_disable` and RCU readers only disable preemption.
- That holds on the SMP kernel because Linux code runs on **one CPU at a time, under the shim's own Linux lock**
  (`linux_compatibility_lock_acquire` in `kernel_bridge.c`), never because of the kernel lock. The Linux lock is a
  sleeping FIFO lock (`kernel/lib/locks/sleep_lock.h`), not recursive:
  - shim threads take it in `linux_compatibility_task_main` before their first Linux instruction and keep it while
    they run;
  - every other thread takes it in `linux_compatibility_call_enter` (a user thread in a DRM ioctl or a Bluetooth socket
    call, the network thread transmitting on a Wi-Fi netdev) unless it already holds it, and the outermost
    `linux_compatibility_call_leave` drops it again; memory reclaim uses `linux_compatibility_call_try_enter`, which
    gives up instead of waiting;
  - it is dropped whenever a Linux thread sleeps or yields (`task_block`, `task_yield` in `scheduling.c`), and the
    bridge drops it around calls that may sleep long or take the network lock (firmware reads, interface
    registration) and around user copies that may fault ([bluetooth.md](bluetooth.md#locking-klock-1)); it is taken
    back before Linux code continues, like the kernel lock across `schedule()`.
- So the shim does not depend on the kernel lock: an entry from a system call that runs without the kernel lock (a
  `lock_free` file such as a DRM node, an `AF_BLUETOOTH` socket or `/dev/vhci`, KLOCK-1) is as safe as one under it.
- Lock order: the address-space locks, the network lock and the kernel lock come before the Linux lock
  ([scheduler.md](../kernel/scheduler.md#lock-order)). Waiting for the Linux lock sleeps, which gives up the kernel
  lock.
- Interrupt handlers never run Linux code: the bridge's routine only marks the line and wakes its `irq` thread.
- Every thread that runs Linux code has a `task_struct`: shim threads get theirs when they start, a kernel thread that
  calls in gets one on its first call, and a user thread gets a temporary one for the length of the call, which
  carries its process id and a `struct pid` (DRM keeps one per client). Kernel threads share one `signal_struct`. The
  bridge keeps the task in `thread_t.linux_compatibility_task`; `linux_compatibility_current_refresh()` sets `current`
  from it after every reacquisition of the Linux lock.
- Shim threads have no fixed limit; each is a kernel process of its own, which the kernel services thread frees when
  the thread ends. Blocking with a non-zero preempt count (inside a spinlock, RCU read section or with bottom
  halves off) prints `BUG: scheduling while atomic` once.
- `wake_up_process` always wakes the thread, even when its state already reads `TASK_RUNNING`: the scheduler's wake
  permit makes the extra wake harmless, and a wake that arrives before the thread blocks is kept. So "check a
  condition, then sleep" under the Linux lock cannot race with a waker, and mutexes, rwsems, completions, wait queues,
  `ww_mutex` and SRCU need no lock of their own.
- Sleeps with a timeout (`schedule_timeout`, `msleep`, the `linux-events` thread waiting for the next `timer_list`)
  block in `sched_block_current` with a nanosecond deadline, which arms a kernel timer event. Nothing polls.
- Linux code running on several CPUs at once needs `CONFIG_SMP=y`: real per-CPU areas, ticket spinlocks and tree RCU.
  That is ticket SHIM-SMP in the backlog; until then the Linux lock is the shim's one lock.

### Symbol isolation
- The shim and upstream objects are linked into one relocatable `third_party/linux/build/linux.o`
  (`ld -r -T upstream/linux.ld`, which also gathers the initcall levels like Kbuild's linker script).
- `upstream/isolate.sh` then checks that Linux code calls nothing in the OcarinaOs kernel except `linux_compatibility_*`
  bridge functions, and renames the few names both worlds define (`kmalloc`, `kfree`) to `linux_*` on the Linux side.
- `jiffies` and `jiffies_64` are linker aliases of the kernel's `tick_count`, as `jiffies = jiffies_64` in Linux's own
  `vmlinux.lds`. The kernel is tickless, so `tick_count` moves only on timer interrupts, scheduling and idle exit.
  Every Linux read of the monotonic clock (`ktime_get`) moves it on too, so a thread busy in Linux code on an
  otherwise idle machine never sees a stale `jiffies`.
- Linux compares `jiffies` by signed difference, and L2CAP arms its connect timer at `jiffies + MAX_SCHEDULE_TIMEOUT`.
  The timer tree's key is therefore the expiry clamped to at most `LONG_MAX / 2` ticks ahead, so such a timer sorts
  last and never fires. Keyed by the raw value, it sorted first, hid every other timer, and `linux-events` spun on a
  deadline that seemed to have passed.
- The default kernel links no Linux code at all; `linux_compatibility_initialize` is a weak symbol there, and `kmain`
  prints `[linux] driver compatibility layer: no Linux drivers built in`.

## Architecture
```
 upstream Linux driver (.c, unmodified)          third_party/linux/source/drivers/...   (fetched, never committed)
        │  #include <linux/...>
 upstream headers (+ asm/bug.h override)        third_party/linux/source/include/, kernel/driver_compatibility/linux/include/asm/
        │  calls
 shim implementation (Linux names)              kernel/driver_compatibility/linux/{runtime,memory,device,network,system_call,graphics}/
        │  calls only linux_compatibility_* (stdint types)
 bridges                                        kernel/driver_compatibility/linux/{kernel_bridge,device_bridge}.{h,c}, kernel_bridge_files.c
        │  calls
 OcarinaOs kernel: PMM/VMM, scheduler, shared PCI driver, VFS, serial
```
- Shim folders: `runtime/` (modules, threads, kthread workers, workqueues, timers, RCU and SRCU, printk, strings, firmware, crypto, CPU features), `memory/`
  (allocators, pages, page pools, DMA, MMIO, `mmap` areas), `device/` (device core, PCI, interrupts, I2C
  transfers, misc devices, input), `filesystem/` (files, inodes, character devices, shmem), `network/` (`sk_buff`, net devices, NAPI,
  netlink; `socket/` Linux socket families, `algorithm/` AF_ALG), `system_call/` (user memory,
  `LINUX_COMPATIBILITY_CALL`, poll forwarding for code reached from system calls), `graphics/` (DRM support and self-tests). They include `driver_compatibility/linux/internal.h` by its
  path from `kernel/` (`-iquote kernel`).
- **The bridges are the only shim files that include OcarinaOs headers** (`kernel_bridge.c` for memory, threads and
  PCI; `kernel_bridge_files.c` for files, descriptors, device nodes and mappings; `device_bridge.c` for sockets,
  input and user memory, see [bluetooth.md](bluetooth.md)). The kernel has its own `kmalloc(size)`,
  `kfree`, `virt_to_phys`, `phys_to_virt` and `pci_find_capability` with different signatures. Keeping the two header
  worlds apart, and renaming clashes in `linux.o`, means neither side has to rename anything.
- The bridge headers use only plain C types, because Linux's `<linux/types.h>` and the kernel's `<stdint.h>` disagree
  on `uint64_t`.
- Build (`upstream/upstream.mk`):
  - Shim files are built with the Linux headers as system headers and `-Wall -Wextra -Werror`: a shim warning stops
    the build.
  - Upstream files get Kbuild's warning set (`-Wall` plus Kbuild's `-Wno-*` list). They build in the opt-in target, so
    their warnings are **not** counted by the `WARNING_LIMIT` ratchet. Today the only ones are three
    `-Wmaybe-uninitialized` in `virtio_ring.c`, which GCC also prints on Linux. Upstream code is never edited to
    silence a warning.
  - Code-generation flags follow Kbuild for x86-64 (`-mcmodel=kernel`, no SSE/MMX/red zone, `-fno-strict-aliasing`,
    `-funsigned-char`, `-fshort-wchar`, …).
  - `KBUILD_MODNAME` is the module name, as Kbuild sets it: the file name with `-` replaced by `_`, or the multi-file
    module's name (`virtio_pci` for `virtio_pci_common.c` and `virtio_pci_modern.c`).
  - The default `make` never touches the network or `third_party/`.

### Initialization
- The initcall macros of `include/linux/init.h` put entries into `.initcall<level>.init`; `upstream/linux.ld` gathers
  them between `__initcall0_start` … `__initcall_end`, as Linux's linker script does.
- `kmain` calls `linux_compatibility_initialize()` (`module.c`). It sets up the allocator and starts a `linux-init`
  thread, which:
  1. initializes the radix tree / xarray node cache and the system workqueues;
  2. starts the `linux-events` thread (timers, hrtimers, tasklets, NAPI polls, RCU callbacks, all with bottom halves disabled as in softirq context; `dev_queue_xmit` disables them too);
  3. runs the boot self-tests (see "Self-tests");
  4. sets up the one network namespace (`init_net`);
  5. builds `struct pci_dev`s for the delegated PCI devices;
  6. runs the initcalls in level order, 0 to 7, and then wakes the kernel thread that starts init
     (`linux_compatibility_wait_for_drivers` in `kmain`'s `userspace_start`), so, as on Linux, init and its services
     find the device nodes of the built-in drivers (`/dev/dri/card0` and `renderD128`) already there.
- On the Linux-compat ISO the initcalls are: cfg80211 (registers nl80211), mac80211, `mac80211_hwsim` (two radios),
  the DRM core (its class and debugfs root), virtio-pci, virtio-rng, `virtio_gpu`, `bochs` and
  the Wi-Fi PCI drivers.
- `driver_register` and `device_add` match drivers to devices through the bus `match` and `probe` callbacks, as the
  Linux driver core does. On a match the shim logs `<bus> <device>: bound to driver <name>`.
- `device_add` marks the device registered (`kobj.state_in_sysfs`, read by `device_is_registered`) and `device_del`
  clears the mark. Callers such as Bluetooth's `hci_conn_del_sysfs` pick `device_unregister` or a bare `put_device`
  from it. Without the mark, the last `put_device` freed a device that its parent's child list still linked.

### Delegation table
- Only PCI devices listed in `delegated_devices[]` (`pci.c`) become visible to Linux drivers, plus virtio-gpu
  `1af4:1050` (`delegated_graphics_devices[]`) when the kernel boots with `ocarina.drm=linux`. Today these are virtio-rng
  `1af4:1005` and `1af4:1044`, RTL8822CE `10ec:c822`/`10ec:c82f` (rtw88) and RTL8852AE `10ec:8852`/`10ec:a85a` (rtw89).
- Without the table, upstream `virtio_pci` would claim virtio-net, virtio-blk and virtio-gpu, which have native
  OcarinaOs drivers.
- A native driver and a Linux driver never share a device.
- Adding a Linux driver means adding its device IDs here.

## How the shim maps onto OcarinaOs
| Linux API | OcarinaOs primitive | Notes |
|-----------|--------------------|-------|
| `kmalloc`, `kzalloc`, `krealloc`, `kmem_cache_*` (the 6.18 `*_noprof` entry points) | kernel slab heap (`heap_allocate`, tag `MEMORY_TAG_LINUX_COMPATIBILITY`) up to 2000 bytes with a 16-byte size header; larger requests are PMM blocks (`pmm_allocate_block`) | Memory is physically contiguous and DMA-capable, as in Linux, and shows up in the per-subsystem accounting ([memory.md](../kernel/memory.md)). `page_offset_base` and `phys_base` are set from the kernel's HHDM and load address, so `__pa`/`__va` work. |
| `vmalloc`, `vzalloc`, `kvmalloc` | same as `kmalloc` | Physically contiguous. |
| `vmap`, `vunmap`, `vmalloc_to_page` | `vmm_map_page_array` and the shared kernel mapping window | Borrowed Linux pages, write-back `PAGE_KERNEL`, flags 0 or `VM_MAP`. The caller retains the pages through unmap and TLB shootdown. |
| `alloc_pages`, `__free_pages`, `page_address`, `struct page`, `get_page`/`put_page`, `page_pool_*`, `page_frag_*` | `pmm_allocate_block_below` (tag `MEMORY_TAG_LINUX_PAGES`) plus the vmemmap mapping in `kernel_bridge.c` | Real `struct page` objects in a lazily backed `vmemmap`; the Linux `_refcount` owns the frame ("Pages, vmemmap and page pools" below). |
| `dma_map_page`, `dma_map_sg`, `dma_map_sgtable` | Direct DMA within the streaming mask and any nonzero bus limit. PCI devices expose `dma_parms`. Scatterlists respect maximum segment size and segment boundaries. | A complete validation pass precedes address publication. One DMA segment per input entry, without splitting or coalescing. No address translation or cache maintenance. |
| `dma_alloc_coherent`, `dma_set_mask_and_coherent` | `dma_allocate` under the device's `coherent_dma_mask` and any nonzero bus limit (PMM DMA32 zone for 32-bit masks), zeroed | Identity DMA, so bus address = physical address. Masks below 32 bits are refused. There are no bounce buffers and no IOMMU. |
| `ioremap`, `ioremap_wc`, `iounmap`, `pci_iomap`, `ioread*`/`iowrite*` | `vmm_map_mmio`, `vmm_map_mmio_write_combining`, `vmm_unmap_mmio` | Port-I/O cookies follow `lib/iomap.c` (`PIO_OFFSET` 0x10000). Uncached or write-combining (PAT), 2 MiB pages where aligned, NULL when the window is full ([memory.md](../kernel/memory.md#dma-buffers-and-device-memory)). |
| PCI config access, BARs, `pci_enable_device`, `pci_set_master`, capabilities | shared PCI driver `kernel/hal/bus/pci` | Legacy config space only. Extended capabilities (≥ 0x100) report "absent" until H1 brings ECAM. |
| `pci_alloc_irq_vectors`, `pci_irq_vector`, `pci_enable_msi`, `pci_enable_msix_range`, `request_irq` | `pci_enable_msix` / `pci_enable_msi` with `idt_allocate_vector` per vector; without vectors `pci_attach_interrupt_without_msix` (MSI, else INTx) | `CONFIG_PCI_MSI=y`. INTx is `32 + device index`, message vector *n* is `4096 + 32 × device index + n`. See "Interrupts". |
| `task_struct`, `kthread`-style tasks, `current`, `schedule`, `wake_up_process` | `process_create(PERSONALITY_KERNEL)` + `thread_create` (every kernel stack is 16 KiB with a guard page below, as Linux drivers expect; never DMA from a stack buffer) | A per-thread table in the bridge maps the scheduler thread to its `task_struct`. |
| `wait_queue_head`, `wait_event*`, `completion`, `mutex`, `rwsem` | thread block / wake on the scheduler, under the Linux lock | `wait_event` is upstream's macro; the shim implements `prepare_to_wait_event`, `__wake_up` and the sleeping locks. |
| `spinlock_t`, `rwlock_t` | upstream `CONFIG_SMP=n` versions | They only disable preemption/interrupts; the Linux lock gives the mutual exclusion. |
| RCU | `CONFIG_TINY_RCU`; `call_rcu` callbacks run on `linux-events` | Readers never sleep and no other Linux code runs while one is inside a read-side section, so `synchronize_rcu()` returns at once. |
| `jiffies`, `HZ`, `msleep`, `schedule_timeout`, `timer_list` | `tick_count` (10 ms units, derived from the system clock) | A pending timer owns a node in an expiry-ordered `timerqueue` (O(log n) add and delete, O(1) earliest); `linux-events` runs the expired ones and sleeps until the earliest with one kernel timer event (`kernel/sched/timer.c`). Callbacks run on the `linux-events` thread. |
| `hrtimer`, `ktime_get*` | upstream `lib/timerqueue.c` on `linux-events`; `system_timer_nanoseconds` | `linux-events` sleeps until the earliest hrtimer's nanosecond deadline (`sched_block_current` on the one-shot LAPIC timer), so callbacks run on time instead of on the next 10 ms tick. Boot time = monotonic time; real time adds the CMOS offset. |
| tasklets | queue run on `linux-events` | A tasklet scheduled while disabled is dropped. |
| raw notifier chains | `notifier.c` | Priority-ordered, locked by their users (rtnl). |
| `udelay`, `ndelay` (`__udelay`, `__const_udelay`, `__ndelay`) | port `0x80` writes (about 1 µs each) | Short delays only, as in Linux. |
| `get_random_bytes`, `get_random_u*` | the kernel ChaCha20 generator (`kernel/lib/crypto/random.c`) through the bridge | Cryptographic once the kernel pool is seeded. |
| `sk_buff` | `skbuff.c`: linear buffers only | Clones share data through `dataref`; page fragments are copied into the linear part. No GSO, no checksum offload. |
| `net_device`, rtnl, netdev notifiers, `init_net` | `netdevice.c` | One network namespace. Ethernet-framed netdevs become OcarinaOs network interfaces (see "Networking and Wi-Fi"). |
| generic netlink | `netlink.c`: families on the kernel's `NETLINK_GENERIC` registry | `genl_register_family` hands the family's name, operations (with nlctrl's `GENL_CMD_CAP_*` flags) and multicast groups to `kernel/compatibility/linux/network/netlink/generic_netlink.c`, which assigns the id (from 19) and group offset. Requests run as `genl_family_rcv_msg`: policy parse (liberal with `GENL_DONT_VALIDATE_*`), `GENL_ADMIN_PERM` check, `pre_doit`/`doit`/`post_doit`, or `start`/`dumpit`/`done` driven by the reader draining its socket; `genl_mutex` for families without `parallel_ops`. `netlink_unicast`, `genlmsg_multicast_allns` and `genl_notify` deliver to the kernel's sockets; `NETLINK_URELEASE` reaches the netlink notifier chain. |
| `crypto_aead` `ccm(aes)` and `gcm(aes)`, `crypto_shash` `cmac(aes)` | `crypto.c` on upstream `lib/crypto/aes.c`, `aesgcm.c` and `gf128mul.c` | CCMP, GCMP (128 and 256), BIP-CMAC and BIP-GMAC; each AEAD dispatches through its `aead_alg` callbacks, as the crypto API does. FILS (`ctr(aes)` skcipher) returns `-ENOENT`, so mac80211 refuses FILS. |
| `nla_*`, `rhashtable`, `rbtree`, `ctype`, ratelimit, `gcd`, `crc32`, ARC4 | upstream `lib/` files | `lib/crc/crc32table.h` is generated by `prepare.sh` with the host program `gen_crc32table`. |
| `workqueue_struct`, `queue_work`, `delayed_work` | one worker thread per queue, started lazily | Ordered and unbound queues share the same model. A queue whose worker cannot start hands its work to `system_wq`; `destroy_workqueue` lets the worker finish and exit. |
| `xarray`, `idr`, `ida`, scatterlists, bitmaps | upstream `lib/` files | Built unmodified. |
| `request_firmware` | VFS `vfs_lookup("/lib/firmware/<name>")` | See "Firmware". |
| `printk`, `dev_*`, `pr_*`, `netdev_*` | The kernel log ([logging.md](../kernel/logging.md#kernel-log)), prefix `[linux] ` | `%pV`, `%pM`, `%pMR` and `%p` are supported. `KERN_*` levels become the record level (none: warning), `KERN_CONT` continues the line. `sscanf` knows `%d %u %x %n`. |
| device model, devres, `kobject`, classes, `device_create`, faux devices, platform drivers | own lists | A class keeps its added devices for `class_find_device`. Class devices with a node or with `dev_groups` appear in `/sys` (see "Files and device nodes"); other sysfs attributes are accepted and ignored. Platform drivers are never matched (their one user, `mac80211_hwsim`, binds its devices itself). |
| module parameters | compiled-in defaults | Nothing parses a Linux command line. |
| `sock_register`, `struct socket`, `proto_ops`, `sk_*` callbacks, `sockfd_lookup` | `network/socket/` behind `kernel/compatibility/linux/network/driver_socket/` | Linux socket families become Linux-ABI socket families; buffers arrive as kernel copies ([bluetooth.md](bluetooth.md#sockets)). |
| `AF_ALG` `ecb(aes)`, `cmac(aes)`; `crypto_kpp` `ecdh` | `network/algorithm/`, `runtime/crypto_kpp.c` on upstream `crypto/ecdh.c` | For BlueZ's emulator and SMP ([bluetooth.md](bluetooth.md#af_alg)). |
| `misc_register`, `file_operations` | `device/misc_device.c` on the shim's character devices (`filesystem/file.c`, `kernel_bridge_files.c`) | `/dev/<name>` with the misc major, as `drivers/char/misc.c`; each open gets its own `struct file` ([bluetooth.md](bluetooth.md#character-devices)). |
| `input_dev`, input handlers | `device/input.c` | Every Linux input device is a native `/dev/input/eventN` ([bluetooth.md](bluetooth.md#input-h36)). |
| `copy_*_user`, `get_user`, `put_user`, `capable` | `system_call/user_access.c` on the kernel's user-memory helpers | ([bluetooth.md](bluetooth.md#user-memory)). |

### Interrupts
- `pci_alloc_irq_vectors` (`device/pci_vectors.c`) tries MSI-X, then one MSI vector, then INTx, as
  `drivers/pci/msi/api.c` does. Each MSI-X entry gets its own IDT vector (`idt_allocate_vector`) and is programmed
  with `pci_enable_msix`; at most 32 vectors per device. `pci_irq_vector` returns the vector's Linux interrupt number,
  and `pci_free_irq_vectors` clears the enable bits (`pci_disable_message_interrupts`), turns INTx back on and
  returns the IDT vectors. Affinity masks are ignored: Linux code runs on one CPU at a time.
- `pci_enable_msix_range` accepts entries `0..n-1` in order, which is what every linked driver passes.
- `request_threaded_irq` on a message vector only installs the line's signal; on the INTx number it attaches the
  device's interrupt with `pci_attach_interrupt_without_msix`: MSI if the device has it, else INTx through the IOAPIC.
- The handler needs the Linux lock, so it cannot run in interrupt context. The bridge's interrupt routine only marks
  the line pending and wakes the line's own `irq` thread, which runs the handler and the threaded handler. A threaded
  handler that sleeps therefore stalls no timer, tasklet or other interrupt line.
- `free_irq` and `disable_irq` wait for the handler pass that is running (`synchronize_irq`). `free_irq` first marks
  the action removed, so no later pass calls it, then waits, then unlinks it; a storm on the line cannot delay it.
  The last `free_irq` of a line detaches the PCI interrupt and ends its thread.
- A level-triggered INTx would fire again at once, so the bridge sets the device's *Interrupt Disable* command bit
  until the handler has run (the trick VFIO uses for INTx). MSI is edge-triggered and needs no masking.
- The `irq` threads and `linux-events` block when nothing is pending: no polling, no periodic wakeups.
- Smoke step 7 checks both paths: virtio-rng with `vectors=0` (no MSI-X) on `(1af4:1005) interrupt: INTx`, and
  Linux virtio-gpu with one MSI-X vector per queue plus config (`virtio-pci 0000:00:01.0: 3 MSI-X vectors`).

### Pages, vmemmap and page pools
Linux inlines (`page_to_pfn`, `pfn_to_page`, `page_address`, `page_ref_*`, `compound_head`, the `page->pp` fields) run unchanged on our frames.
- **Layout.** `SPARSEMEM_VMEMMAP` makes `pfn_to_page(pfn)` the address `vmemmap_base + pfn * sizeof(struct page)`
  (56 bytes with this configuration, checked at build time). `vmemmap_base` is `0xFFFFEA0000000000` (PML4 entry 468, the Linux default) and
  `page_offset_base` is the HHDM, so `page_address` and `virt_to_page` are plain arithmetic. The range is only
  *reserved* at boot (`linux_compatibility_vmemmap_reserve`: the top-level entry, so every page map shares it, and only
  when the shim is linked).
- **Lazy backing.** A vmemmap page is mapped (zero-filled, NX) only when the shim hands out a frame it covers: every
  `kmalloc` block, coherent DMA buffer and page-API allocation goes through `kernel_bridge.c`, which maps the covering
  vmemmap pages first. One backing page holds 73 `struct page`, so it covers about 292 KiB of RAM and costs 4 KiB (1.4%) at
  worst, and nothing for untouched memory. Backing pages are kept: they are bounded by the RAM the shim ever handed
  out, divided by 64. Small `kmalloc` objects live in kernel-heap slabs the shim does not cover; `virt_to_page` of one is
  arithmetic only and must not be dereferenced (no Linux code in the build does).
- **Ownership.** Frames from `alloc_pages`, `get_free_pages`, `alloc_pages_exact`, page pools and page fragments are
  PMM blocks tagged `MEMORY_TAG_LINUX_PAGES` (visible in `/proc/memory_tags`). Their struct page is reset at allocation
  and the head's `_refcount` is 1; tail pages of an allocation point at the head through `compound_head`, so
  `put_page` on any of them acts on the head. The Linux refcount is the only count: `__folio_put` (reached when
  `put_page` drops it to zero) returns the block to the PMM, whose own reference stays 1 for the block's whole life.
  The block length comes from the PMM block header, so there is no second record of the order. `__GFP_DMA`/`__GFP_DMA32`
  select the PMM DMA32 zone. `__folio_put` ignores frames of another tag (the owner frees those).
- **Page fragments.** `page_frag_alloc` follows Linux's page-count bias: one order-0 page per cache, `_refcount` raised
  once by the bias, every fragment taking one count from it; `page_frag_free` drops one count of the head page.
- **Page pools.** `page_pool.c` implements `page_pool_create`, `page_pool_destroy`, `page_pool_alloc_pages` and
  `_netmems`, `page_pool_alloc_frag` and `_netmem` (the `frag_page`/`frag_users`/`frag_offset` scheme of
  `net/core/page_pool.c`), `page_pool_put_unrefed_page` and `_netmem`, `page_pool_put_netmem_bulk`,
  `page_pool_update_nid` and `page_pool_enable/disable_direct_recycling`. The pool's own `alloc.cache` array
  (at most `pool_size`, 128 entries) is the free list: a recycled page is pushed, an allocation pops, so both are O(1)
  and there is no scan. A page returns to the cache only while the pool is its sole owner (`_refcount == 1`);
  otherwise, or when the cache is full, it is released (`put_page`). With `PP_FLAG_DMA_MAP` the page is mapped once
  at allocation (`page->dma_addr`), synced for the device when `PP_FLAG_DMA_SYNC_DEV` is set, and unmapped when it
  leaves the pool. `page_pool_destroy` empties the cache; a pool with pages still in flight is freed by the last
  release (`pages_state_hold_cnt` against `pages_state_release_cnt`), so there is no polling work item.
- **sk_buff.** `build_skb`, `napi_build_skb` and `__build_skb` set `head_frag`; releasing the head goes to the
  page pool for a recycled pool page (`pp_recycle`) and to `page_frag_free` otherwise.
  `skb_add_rx_frag` still copies the fragment into the linear part, then drops its page reference the same way.

### I2C and DDC
- `device/i2c.c` is the part of Linux's I2C core GPU drivers use: `i2c_add_adapter` and `i2c_add_numbered_adapter`
  number adapters with an IDA and register them as `i2c-<n>` devices, `i2c_del_adapter` waits for the release, and
  `i2c_transfer` holds the adapter's bus lock (`lock_ops`, else one shared mutex) and retries on `-EAGAIN`.
- Linux's `drivers/i2c/algos/i2c-algo-bit.c` is built unmodified (`CONFIG_I2C_ALGOBIT`): drivers that bit-bang DDC
  over GPIO pins (radeon, i915's GMBUS fallback, many display bridges) hand it their line callbacks.
- Boot self-test (`device/i2c_bit_self_test.c`): a simulated EDID EEPROM at address 0x50 answers on two open-drain
  lines; `drm_probe_ddc` finds it, an offset write plus repeated-START read returns the 128-byte base block, and
  `drm_edid_valid` accepts it (`[linux] self-test: i2c-algo-bit read a valid EDID over DDC from a simulated EEPROM`).

### Backlight
- Linux's `drivers/video/backlight/backlight.c` is built unmodified (`CONFIG_BACKLIGHT_CLASS_DEVICE`). A GPU driver's
  panel backlight (`intel_backlight`, `amdgpu_bl0`, `nv_backlight`) appears as `/sys/class/backlight/<name>` with
  `brightness`, `actual_brightness`, `max_brightness`, `type`, `scale` and `bl_power`, served through "Device attributes in sysfs".
- A `BACKLIGHT_RAW` (native) backlight makes the ACPI video backlights (`acpi_videoN`, [platform.md](platform.md#backlight-kernelhalplatformacpidevicesacpi_videoc))
  leave sysfs, as Linux's `video_detect` prefers the native one on current firmware. The ACPI video brightness keys
  stay: they arrive as `KEY_BRIGHTNESSUP`/`DOWN` on the "Video Bus" evdev device, and the desktop writes the native
  backlight's `brightness`.
- Boot self-test (`device/backlight_self_test.c`): a simulated panel registers a platform backlight, its sysfs files
  read back the properties, a write of 42 reaches `update_status` and `actual_brightness`, a write above the maximum is
  refused, `backlight_device_get_by_name` finds it, and after unregistering its files are gone
  (`[linux] self-test: backlight class set and read a panel's brightness through /sys/class/backlight`).

### PRIME render offload
- A hybrid laptop renders on one GPU and scans out on the other: the render card exports a buffer as a dma-buf
  (`PRIME_HANDLE_TO_FD`), and the display card imports it (`PRIME_FD_TO_HANDLE`) and makes a framebuffer of it. Mesa
  does this for `DRI_PRIME` and Vulkan device selection; the compositor does it for a game on the discrete GPU.
- Smoke step 7 checks it with two Linux DRM drivers in one QEMU: `virtio_gpu` renders (shmem buffers, its own dma-buf
  operations) and Linux's `cirrus-qemu` (`CONFIG_DRM_CIRRUS_QEMU`, GEM shmem helpers, `drm_gem_shmem_prime_import_no_map`)
  displays. `drm_test` finds both cards, imports the render card's dumb buffer on the display card, sets it on the
  display CRTC (the shadow-plane blit maps it through `dma_buf_vmap`), maps the dma-buf itself (Linux refuses
  `MAP_DUMB` of an imported buffer) and sees a pixel the render card writes afterwards
  (`[drm-test] PRIME offload: cirrus-qemu scanned out a buffer virtio_gpu rendered`). bochs cannot take part: its VRAM
  objects have no page list to share.

### Hybrid graphics: vga_switcheroo and the lid
- Linux's `drivers/gpu/vga/vga_switcheroo.c` is built unmodified (`CONFIG_VGA_SWITCHEROO`). The GPU drivers register
  with it: amdgpu and radeon as clients plus their ATPX handler, nouveau as a client plus its Optimus `_DSM`
  handler, i915 as the integrated client, and the HDA driver as the discrete GPU's audio client. Those handlers live in
  the vendor drivers; this layer gives them the core: client ids from the handler, the audio function bound to its
  GPU, DDC switching so the inactive GPU can read the panel's EDID, and the power domain whose runtime suspend
  switches the mux to the integrated GPU and powers the discrete one off (D3cold, needs `CONFIG_PM`).
- Not there yet: the switch control (Linux's `debugfs` file `vgaswitcheroo/switch`; there is no `debugfs`) and the VGA
  arbiter (`CONFIG_VGA_ARB`), so no client is marked as the boot GPU and a mux switch cannot be asked for. Muxless
  laptops (almost all current ones) need neither: they use PRIME offload and runtime D3cold.
- Boot self-test (`graphics/switcheroo_self_test.c`): two simulated GPUs and the discrete GPU's audio function
  register, then a simulated handler; vga_switcheroo enables itself, takes the client ids from the handler, tells the
  audio client its GPU, switches DDC to the discrete GPU and back, and disables itself when the clients leave
  (`[linux] self-test: vga_switcheroo bound two GPUs and an audio function to a simulated ATPX/_DSM handler`).
- `acpi_lid_open` (`device/acpi_button.c`, `CONFIG_ACPI_BUTTON`) answers from the kernel's lid device
  ([platform.md](platform.md)): 1 open, 0 closed, `-ENODEV` without a lid. nouveau and radeon use it to report a
  closed laptop panel as disconnected. Turning the panel off when the lid closes is the compositor's job, as with
  logind: the lid is an evdev `SW_LID` switch.

### Write-combining
- A Linux driver's memory type reaches the user's page tables. `vmf_insert_pfn` records the area's `vm_page_prot`,
  `remap_pfn_range` its own protection; `linux_compatibility_mapping_page` returns the physical address with the
  `_PAGE_CACHE_MASK` bits (PWT, PCD, PAT) in its low bits, and the fault path (`address_space.c`) puts them into the
  PTE and keeps them through `mprotect`. The PAT is Limine's layout, so `pgprot_writecombine` is entry 5 and
  `pgprot_noncached` entry 3, the same entries `vmm_map_mmio_write_combining` and `vmm_map_mmio` use.
- `set_pages_array_wc` flushes the pages from the CPU caches (`drm_clflush_pages`) and leaves the direct map
  write-back. Nothing writes through the direct-map alias afterwards, so no dirty line can overwrite what the device or a
  WC mapping wrote; reads through both aliases rely on the CPU keeping its caches coherent across memory types
  (self-snoop).
  Changing the direct map itself (splitting its 2 MiB and 1 GiB pages, as Linux's `set_memory_wc` does) is still open.

### Self-tests
The `linux-init` thread runs three checks before the initcalls; smoke step 7 expects all three lines:
- 64 workqueues, each with its own live worker thread, run and flush one work item each, then are destroyed
  (`[linux] self-test: 64 workqueues ran their work on 64 worker threads`).
- A storm thread keeps signalling a simulated line shared by a sleeping threaded handler and a plain one; `free_irq`
  of the sleeping one, called while it sleeps, must return only after it finished, it must never run again, and the
  other handler must keep running (`[linux] self-test: free_irq during an interrupt storm waited for the sleeping handler`).
- `page_self_test` (`page.c`): the vmemmap backing grows by at most the pages a fresh 64-page block needs, and is kept
  when the block is freed and allocated again; fragment refcounts balance to zero and free the page; a page pool (DMA-mapped, 3 slots) allocates, recycles
  into its cache, releases a page that another owner still holds, hands out fragments of one page, and is destroyed
  with one page still in flight, which the last release frees; the block count of the `linux_pages` tag returns to its
  start (`[linux] self-test: page pool, fragments and lazy vmemmap backing`).

### Firmware
- `request_firmware(name)` reads `/lib/firmware/<name>` through the VFS. This is the same path and name scheme as Linux,
  so `linux-firmware` files can be used unchanged.
- `request_firmware_nowait` runs the load on `system_wq`.
- The VFS root is a ramfs filled from Limine modules: a module whose command line is `firmware:<name>` becomes
  `/lib/firmware/<name>` (`kernel/core/main.c`). The Linux-compat ISO packs `regulatory.db` this way.
- The shim starts after `root=PARTUUID=` switched `/` to the disk (`root_filesystem_mount` runs first in `kmain`),
  so an installed system loads `/lib/firmware/<name>` from its root partition; files must be stored uncompressed
  (Linux's `.zst`/`.xz` fallback is not built).
- `linux-firmware` has its own per-file licenses. Like the kernel source, it is fetched at build time, only the files
  a driver needs, and is never committed.

## Networking and Wi-Fi
- cfg80211 (`net/wireless`), mac80211 (`net/mac80211`) and `mac80211_hwsim` are built unmodified and linked into the
  Linux-compat ISO. Their sources are `LINUX_CFG80211_SOURCES`, `LINUX_MAC80211_SOURCES` and `LINUX_WIRELESS_SOURCES`
  in `upstream/upstream.mk`; debugfs, mesh-only and LED files are left out by the configuration.
- At boot `mac80211_hwsim` creates two radios (`phy0`, `phy1`) with station interfaces `wlan0` and `wlan1`, plus the
  `hwsim0` radiotap monitor.
- **Bridge to `kernel/net`.** `register_netdevice` registers every `ARPHRD_ETHER` netdev as an OcarinaOs network
  interface under its own name (`linux_compatibility_network_register`, driver name `linux`), so `wlan0` and `wlan1`
  appear next to the native NICs. The netdev's ifindex is the interface's: kernel and shim interfaces share one index
  space, and other netdevs (the `hwsim0` monitor) take an index from the same counter. A by-index xarray serves
  `__dev_get_by_index`. `register_netdevice` sends `NETDEV_POST_INIT` (cfg80211 sets `wdev->netdev` there) before
  `NETDEV_REGISTER`.
  - Up and down: a new netdev starts down. `SIOCSIFFLAGS` or `RTM_NEWLINK` with `IFF_UP` calls the interface's
    `set_up`, which runs `dev_open` or `dev_close` under rtnl (`linux_compatibility_network_open`, by ifindex, since
    the netdev may be gone after a sleep). `dev_open` follows Linux `__dev_open`: `NETDEV_PRE_UP`, `ndo_validate_addr`,
    `ndo_open`, `IFF_UP`, `ndo_set_rx_mode`, `NETDEV_UP`; the new state goes back to `kernel/net`.
  - Send: the interface's `send` builds an `sk_buff` and calls `dev_queue_xmit` (`linux_compatibility_network_transmit`).
  - Receive: `netif_receive_skb` copies the frame, with the Ethernet header that `eth_type_trans` pulled, into
    `network_interface_receive_deferred`; the network thread processes it later, so `kernel/net` never runs inside
    mac80211's RCU section or on `linux-events`, and a hwsim frame delivered during a send cannot re-enter the stack.
  - Link: up when the netdev is running and has carrier. Carrier changes, `dev_close` and unregister call
    `linux_compatibility_network_link_changed()`, which wakes the network thread to refresh the link (DHCP starts on
    link up). The interface is marked interrupt-driven, so it costs no per-tick polling. Unregistering the netdev
    removes the interface (`network_interface_unregister`: address, routes, DHCP client, queued frames, `RTM_DELLINK`).
- **Regulatory database.** cfg80211 loads `/lib/firmware/regulatory.db` through `request_firmware`; the Linux-compat ISO
  packs it from the Ubuntu `wireless-regdb` package, fetched at build time. Unsigned use is allowed
  (`CONFIG_CFG80211_REQUIRE_SIGNED_REGDB=n`); `iw reg set DE` checks it in smoke step 14.
- **Generic netlink to userspace.** `nl80211` (id 19) and `MAC80211_HWSIM` (id 20) are reached from `NETLINK_GENERIC`
  sockets (`kernel/compatibility/linux/network/netlink/netlink_socket.c`, [linux-abi.md](../kernel/linux-abi.md#sockets)); `iw dev` lists `wlan0` and
  `wlan1` in smoke step 14. A user thread that calls into the shim (a netlink request, `SIOCSIFFLAGS`, a transmit) gets
  a temporary `task_struct` for the call (`linux_compatibility_call_enter`/`_leave`); one spare is kept, so it costs no
  allocation per call.
- **Association.** Unmodified Ubuntu `hostapd` and `wpa_supplicant` associate the two radios (WPA2-PSK with CCMP, WPA3-SAE
  with GCMP and PMF). Both use nl80211 control-port frames for EAPOL, so no EAPOL passes through the netdev; their
  AF_PACKET l2_packet socket and busybox `udhcpd` use `kernel/compatibility/linux/network/packet/packet_socket.c`. A netdev that asks for per-CPU
  statistics (`pcpu_stat_type`, as mac80211 does) gets them in `register_netdevice`, as `net/core/dev.c` does.

## Proof: why virtio-rng, not bochs DRM
- **virtio-rng exercises the whole stage-1 surface with little code:**
  - PCI discovery, capability walk, BAR mapping;
  - two buses (PCI and virtio), with the upstream virtio-pci driver creating a child virtio device;
  - virtqueue DMA with coherent memory, interrupts, completions, workqueues, IDA and initcall ordering.
- **No native OcarinaOs driver uses that device.**
- **The virtio core is reusable.** Later Linux virtio drivers need it: virtio-input, virtio-snd, virtio-crypto.
- **bochs DRM (`drivers/gpu/drm/tiny/bochs.c`) was rejected for stage 1:** it pulls in the DRM core, the KMS atomic
  helpers, fbdev emulation and the GEM VRAM helpers on TTM. That is the stage-2 surface, roughly 100k lines of
  upstream code, with no way to test the basics separately. Since stage 2 links that surface anyway, bochs is the
  second Linux DRM test case (GEM VRAM on TTM next to virtio_gpu's GEM shmem). It owns the device only under
  `ocarina.drm=linux`; the native `kernel/drivers/gpu/bga/bga.c` only saves the VBE registers around S3.

## Build and test
```bash
make linux-compatibility-fetch   # sparse, shallow, filtered clone of v6.18 into third_party/linux/source
make linux-compatibility-iso     # kernel + upstream objects -> third_party/linux/build/ocarina-linux-compatibility.iso
make test                         # smoke steps 7 (virtio-rng) and 14 (Wi-Fi) boot that ISO on q35 and check the log
```
- **Fetch** (`upstream/fetch.sh`): `git clone --depth 1 --filter=blob:none --sparse` from the GitHub mirror, then
  `git sparse-checkout set` with `LINUX_UPSTREAM_SPARSE_PATHS`.
  - git.kernel.org does not support filtered clones; the full download is about 270 MB.
  - The checkout keeps the whole `include/` and `arch/x86/include/` trees (headers only; about 80 MB on disk) plus
    the `.c` files the build uses. Changing `LINUX_UPSTREAM_SPARSE_PATHS` widens the existing checkout; only a new tag
    clones again.
  - Patches in `kernel/driver_compatibility/linux/upstream/patches/*.patch` are applied after the checkout. There are none
    today: all upstream files build unmodified.
- **Smoke step 7:**
  - It runs the test only if `third_party/linux/source/.fetched` exists. Otherwise it prints a `SKIP` line, so
    `make test` stays offline-safe.
  - Expected lines:
    - `[linux] driver compatibility layer (Linux 6.18 API)`
    - `pci 0000:00:03.0: bound to driver virtio-pci`
    - `virtio virtio0: bound to driver virtio_rng`
    - `hwrng virtio_rng.0: registered, read 16 random bytes: …`
    - `[PCI] 00:03.0 (1af4:1005) interrupt: INTx`
- **Smoke step 14** boots the same ISO with no NIC (`-nic none`) and checks that cfg80211 and `mac80211_hwsim` register
  their netlink families, that `phy0`/`phy1` select `minstrel_ht`, that `wlan0`/`wlan1` register, and that `wlan1`
  became an OcarinaOs interface (`(linux) MAC=02:00:00:00:01:00`). Its test disk then sets the country (`regulatory.db`),
  starts `hostapd` and `wpa_supplicant` for a WPA2-PSK and a WPA3-SAE round, and pings across after the DHCP lease
  ([testing.md](../testing.md)). It is skipped like step 7.
- **Real Wi-Fi drivers:** `upstream/kbuild_objects.sh` reads their Kbuild Makefiles with `upstream/linux.config` and
  writes `third_party/linux/build/wifi_drivers.mk`: the file list and each file's `KBUILD_MODNAME` (its composite object,
  such as `rtw88_8822ce` or `iwlmvm`), so a new chip only needs its `CONFIG_` option. all four are linked into
  the ISO as well (rtw88, rtw89, iwlwifi, mt76), see ticket 3.6.
- **Adding an upstream driver:**
  1. Add its directory to `LINUX_UPSTREAM_SPARSE_PATHS`.
  2. Add its `.c` files to `LINUX_UPSTREAM_SOURCES`.
  3. Add its PCI IDs to `delegated_devices[]`.
  4. Implement the missing shim API until it links. The linker's undefined-symbol list is the to-do list. Prefer
     adding a self-contained upstream `lib/` file over writing the function again.

## Licensing
- OcarinaOs is GPL-2.0-only, the same as Linux (owner decision, 2026-12-12; see `LICENSE`). Linking GPLv2 Linux drivers
  into the kernel is therefore allowed.
- The shim is OcarinaOs code under the same license. It includes Linux's headers from the fetched source; the only
  header it carries, `include/asm/bug.h`, is written for OcarinaOs.
- Upstream source stays **out of git**. It is fetched at build time into ignored `third_party/linux/`. This keeps the
  repository small and makes our own changes reviewable as small patch files.
- A binary that ships with Linux drivers in it must offer the matching source. The pinned tag plus
  `upstream/patches/` define it exactly.
- NVIDIA's open kernel modules are dual MIT/GPLv2 and fit. Firmware blobs keep their own licenses and are loaded at run
  time, never linked.

## Stage plan and tickets
Each ticket lists what it needs, what to build, and how it is checked.

### Stage 1: core shim + virtio proof (done)
- [x] 1.1 Shim library: memory, locking and waiting, time, work, data structures, PCI, DMA, device model, devres,
  firmware, logging, module macros.
- [x] 1.2 Opt-in upstream build: fetch, build, link, boot in QEMU. Smoke step 7.

### Stage 1b: platform integration (after H1, H3, H5 are merged)
- [x] 1.3 **Real interrupts.** Done 2026-12-12: `request_irq` attaches MSI or INTx through `pci_attach_interrupt`,
  handlers run on per-line `irq` threads, and the per-tick polling is gone (see "Interrupts").
  MSI-X with several vectors per device done 2026-12-19 (hw-gpu): `CONFIG_PCI_MSI=y`, `pci_alloc_irq_vectors`.
- [ ] 1.4 **Firmware files.** Partly done 2026-12-14: Limine modules named `firmware:<name>` appear as `/lib/firmware/<name>`, and `regulatory.db` loads that way (smoke step 14). Open: the `linux-firmware` files of the real drivers (ticket 3.6).
  - Fetch the needed `linux-firmware` files at build time.
  - Interim: pack them as Limine modules under `/lib/firmware`. Final: load from the H5 root filesystem.
  - Check: a test driver loads a named file with `request_firmware`.
- [ ] 1.5 **Shared helpers from H3.**
  - Back the bridge's coherent DMA with `kernel/mm/physical/dma.c` (`dma_allocate`, `dma_memory_barrier`). Done with REV-15.
  - Back `udelay` with `poll_delay_microseconds` (`kernel/hal/cpu/poll.h`).
  - Back the H1 wait queue with `thread_block`/`thread_wake`.
- [ ] 1.6 **PCIe ECAM.** Needs H1 MCFG.
  - Extended config space, so `pci_find_ext_capability`, AER, resizable BAR and ATS work.
- [x] 1.7 **Move to the newest LTS (6.18).** Done 2026-12-12: the shim now builds against upstream headers, and the
  proof passes on 6.18.

### Stage 2: DRM core + TTM + amdgpu (real hardware only)
QEMU has no AMD GPU, so the check for every ticket is a real Radeon (RDNA2 or newer) logging through serial or the
framebuffer.
- [ ] 2.1 **Upstream infrastructure, built unmodified:**
  - `drivers/dma-buf` (dma-fence, dma-resv, sync_file);
  - `drivers/gpu/drm` core (drm_drv, drm_file, drm_ioctl, GEM, PRIME, KMS atomic + helpers, drm_mm, drm_buddy, drm_exec,
    the scheduler);
  - `drivers/gpu/drm/ttm` (all of it since 2026-12-19, with the TTM self-test).
- [ ] 2.2 **Shim API for that infrastructure:**
  - Locking and data structures: `ww_mutex`, `rbtree` + interval tree, `rhashtable`, real `struct page` array.
  - Memory: PAT write-combining for pages and user mappings (`set_memory_wc`/`uc`, `pgprot_writecombine`),
    `dma_map_sg`/`sg_table`, `shmem_file_setup` for GEM. User mappings honour the driver's memory type and
    `set_pages_array_wc` flushes caches since 2026-12-19 (see "Write-combining"); the direct-map split is open.
  - Threads and time: `kthread_*`, `hrtimer` on the LAPIC timer (done 2026-12-19), `pm_runtime` stubs (the headers'
    `CONFIG_PM=n` inlines).
  - Interfaces: `debugfs` stubs, `i2c_adapter` for DDC, backlight and hwmon registration. I2C adapters and
    `i2c-algo-bit` done 2026-12-19 (see "I2C and DDC").
- [ ] 2.3 **`/dev/dri/card0` and `renderD128`.**
  - Bridge `struct file_operations` (open, release, `unlocked_ioctl`, mmap, poll, read) onto devfs.
  - `vm_area_struct` + `vm_operations_struct.fault` onto the VMM page-fault path, so GEM objects can be mmapped.
  - Coordinate with the H6 DRM ioctl work: one `/dev/dri` front end, with virtio-gpu native and amdgpu through the shim.
- [ ] 2.4 **ACPI for amdgpu.** Needs H1 ACPI.
  - VFCT table (VBIOS), ATIF/ATCS methods as stubs returning "not supported", `acpi_dev_*` lookups.
- [ ] 2.5 **amdgpu itself.**
  - `drivers/gpu/drm/amd` with the DC display core and the IP blocks for one generation first.
  - Firmware `amdgpu/*.bin` (ticket 1.4). MSI (ticket 1.3).
  - Check: KMS modeset on a real monitor, then Mesa radeonsi/RADV on top (needs H5).
- [ ] 2.6 **i915/xe and NVIDIA.**
  - i915/xe adds `io-mapping`, IOSF-MBI, OpRegion (ACPI), `mmu_notifier` for userptr, `i2c-algo-bit`.
  - NVIDIA open modules (`nvidia.ko`, `nvidia-drm.ko`, `nvidia-modeset.ko`) need GSP firmware and the same DRM surface.

### Stage 3: Wi-Fi
- [x] 3.1 **Networking surface in the shim.** Done 2026-12-12: linear `sk_buff`, `net_device`, rtnl, notifiers, one
  network namespace, and the bridge to the `kernel/net` interface layer. Still open: NAPI, page-fragment `sk_buff`s,
  `rfkill` (needed by real drivers).
- [x] 3.2 **netlink to userspace.** Done 2026-12-13: `AF_NETLINK` sockets, nlctrl, `doit`/`dumpit` dispatch into the
  shim, rtnetlink requests, `dev_open`, one shared ifindex space (see "Networking and Wi-Fi").
- [x] 3.3 **Crypto.** Done 2026-12-12 for CCMP and BIP-CMAC, 2026-12-14 for GCMP and BIP-GMAC: a minimal crypto API (`crypto.c`) on upstream
  `lib/crypto` AES and AES-GCM. FILS (`ctr(aes)`) is not provided.
- [x] 3.4 **Upstream cfg80211 and mac80211.** Done 2026-12-12: built unmodified and linked. `regulatory.db` is packed into the ISO since 2026-12-14.
- [x] 3.5 **`mac80211_hwsim`, the QEMU test vehicle.** Done 2026-12-14.
  - Check 1 (in kernel): two radios register and their station interfaces join the OcarinaOs network stack (smoke
    step 14), `ip link set wlan0 up` opens it and `iw dev` lists both over nl80211.
  - Check 2: done 2026-12-14. `hostapd` on `wlan0` (`phy0`), `wpa_supplicant` on `wlan1` (`phy1`): WPA2-PSK with CCMP, then WPA3-SAE with management frame protection and GCMP; busybox `udhcpd` leases to the kernel DHCP client and `ping -I wlan1` crosses the link (smoke step 14).
- [ ] 3.6 **Real drivers on real hardware.** Partly done 2026-12-14 (QEMU has none of these chips).
  - `rtw88` (RTL8822CE) and `rtw89` (RTL8852AE) are **linked** into the Linux-compat ISO, their PCI IDs are in
    `delegated_devices[]`, and their PCI drivers register at boot (`[linux] pci: driver rtw88_8822ce registered`,
    `rtw89_8852ae`, smoke step 14). The shim gained what they call: NAPI (`napi.c`, polls on `linux-events`),
    `alloc_netdev_dummy`, devres IRQs, PCIe capability access, PCI power states and wake, `netif_device_attach`/
    `detach`, upstream `lib/sort.c` and `lib/bcd.c`. Neither driver reference-counts pages: received frames are
    copied into new skbs.
  - `iwlwifi` + `iwlmvm` (Intel 7000 to AX210) and `mt76` (MT7921E) are **linked** too since 2026-12-14 (part b); their PCI
    drivers register at boot (`[linux] pci: driver iwlwifi registered`, `mt7921e`, smoke step 14). Part a added `kthread.c`,
    `seq_file.c`, `dma_pool_*`, `dmam_*`, `dma_map_sg_attrs`, PCI hot remove and rescan, `pci_reset_function`,
    `pci_assign_resource`, `pcim_iomap*`, `kobject_uevent_env`, `dump_stack`, `devm_kasprintf` and about 40 more symbols.
    Part b added the real `struct page` (see "Pages, vmemmap and page pools"): lazily backed vmemmap, `get_page`/`put_page`,
    `page_frag_*`, `page_pool_*`, `build_skb` and `napi_build_skb`. Intel adapters are delegated by class (0x0280 from
    vendor 8086; iwlwifi's own ID table picks the chip), MT7921E/MT7922/MT7920 by device ID. QEMU has no Intel or MediaTek
    Wi-Fi device, so both are **linked, untested on real hardware**.
  - Every driver needs its firmware (ticket 1.4); their MSI-X vectors come from `pci_alloc_irq_vectors` (ticket 1.3).

### Real-hardware test procedure (ticket 3.6)
1. `make linux-compatibility-fetch && make linux-compatibility-iso`; write
   `third_party/linux/build/ocarina-linux-compatibility.iso` to a USB stick.
2. Firmware: `iwlwifi-*.ucode` + `*.pnvm`, `rtw88/rtw8822c_fw.bin`, `rtw89/rtw8852a_fw.bin`,
   `mediatek/WIFI_RAM_CODE_MT7961_1.bin` + `WIFI_MT7961_patch_mcu_1_2_hdr.bin`. `request_firmware` reads
   `/lib/firmware` in the ramfs, so until ticket 1.4 the files must be packed into the ISO. Without them the driver
   stops at its firmware request, which still proves probing and register access.
3. Boot with a serial console (or a USB serial adapter) and capture the log.
4. Expected: `[linux] pci <address>: [<vendor>:<device>] delegated to Linux drivers`, `bound to driver <name>`,
   `ieee80211 phy0: ...` and `net wlan0: registered`, then the interface line `[NET] eth<N> (linux)`.
5. Report the PCI ID, the firmware lines and the first error to the backlog (ticket HW).

## Known limitations
- MSI-X vectors all target the bootstrap CPU, and multi-message MSI is not offered (drivers get one MSI vector).
- `vmalloc` is physically contiguous. `struct page` exists for frames the shim hands out (see "Pages, vmemmap and page pools"), not for small `kmalloc` objects. `skb_add_rx_frag` copies the fragment.
- DMA is identity-mapped. Masks below 32 bits are refused. There is no IOMMU and no bounce buffering.
- `iounmap` leaves the mapping in place.
- Each workqueue has one worker. Uevents are accepted and dropped.
- Linux code runs on one CPU at a time (the Linux lock; SHIM-SMP lifts it), even on an SMP machine.
- `unmap_mapping_range` forgets recorded frames, but PTEs already in a process stay until it unmaps them.
- The direct map stays write-back under write-combined or uncached pages (see "Write-combining").
- Class files, named attribute groups, binary attributes and kobject attributes are accepted and dropped; only class devices with a device number or `dev_groups` appear in `/sys`.
- Linux module unload is not supported. Drivers are built in, and initcalls run once at boot.
