# Linux driver compatibility layer (phase H7)

OcarinaOs runs **unmodified Linux kernel drivers** through a shim. The shim implements the Linux in-kernel API on top of
OcarinaOs kernel services, in the same way FreeBSD's LinuxKPI does. This is how real GPUs (amdgpu, i915/xe, NVIDIA open
modules) and Wi-Fi (iwlwifi, rtw88/rtw89, mt76) will work. Writing those drivers from scratch is not realistic.

Status (stage 1, moved to Linux 6.18 on 2026-12-12): the shim lives in `kernel/linux_compatibility/`. It is compiled
against **Linux's own headers**, not re-declared copies. Linux 6.18's virtio core, virtio-pci (modern) and virtio-rng,
plus the library code they need (`lib/idr.c`, `lib/xarray.c`, `lib/radix-tree.c`, `lib/scatterlist.c`, `lib/bitmap.c`,
`lib/find_bit.c`, `lib/hweight.c`, `lib/refcount.c`, `lib/iomap.c`, `drivers/pci/iomap.c`), compile unmodified. They probe a
QEMU `virtio-rng-pci` device and read random bytes through a virtqueue. The proof runs in smoke step 7 (`make test`,
after `make linux-compatibility-fetch`).

## Target Linux version
- **Linux 6.18 LTS**, tag `v6.18` (`LINUX_UPSTREAM_TAG` in `kernel/linux_compatibility/upstream/upstream.mk`).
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
- Only one header is replaced: `kernel/linux_compatibility/include/asm/bug.h` (searched before the upstream arch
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

### Threads and the kernel lock
- Linux code assumes `CONFIG_SMP=n`: per-CPU data is a plain variable, spinlocks compile to nothing and `current` is
  the per-CPU `current_task`.
- That holds on the SMP kernel because Linux code runs only in kernel threads, and kernel code runs under the
  **kernel lock** and is not preemptible ([scheduler.md](../scheduler.md)). A Linux thread gives the lock up only when
  it blocks or yields, and sets `current_task` again when it runs.
- So "check a condition, then sleep" cannot race with a waker, and mutexes, rwsems, completions and wait queues need
  no extra locking. A wake that arrives before the thread blocks is kept by the scheduler's wake permit.
- Sleeps with a timeout (`schedule_timeout`, `msleep`, the `linux-events` thread waiting for the next `timer_list`)
  block in `sched_block_current` with a nanosecond deadline, which arms a kernel timer event. Nothing polls.
- When the kernel lock is split per subsystem, the shim needs its own lock with the same rules.

### Symbol isolation
- The shim and upstream objects are linked into one relocatable `third_party/linux/build/linux.o`
  (`ld -r -T upstream/linux.ld`, which also gathers the initcall levels like Kbuild's linker script).
- `upstream/isolate.sh` then checks that Linux code calls nothing in the OcarinaOs kernel except `linux_compatibility_*`
  bridge functions, and renames the few names both worlds define (`kmalloc`, `kfree`) to `linux_*` on the Linux side.
- `jiffies` and `jiffies_64` are linker aliases of the kernel's `tick_count`, as `jiffies = jiffies_64` in Linux's own
  `vmlinux.lds`.
- The default kernel links no Linux code at all; `linux_compatibility_initialize` is a weak symbol there, and `kmain`
  prints `[linux] driver compatibility layer: no Linux drivers built in`.

## Architecture
```
 upstream Linux driver (.c, unmodified)          third_party/linux/source/drivers/...   (fetched, never committed)
        │  #include <linux/...>
 upstream headers (+ asm/bug.h override)        third_party/linux/source/include/, kernel/linux_compatibility/include/asm/
        │  calls
 shim implementation (Linux names)              kernel/linux_compatibility/*.c
        │  calls only linux_compatibility_* (stdint types)
 kernel bridge                                  kernel/linux_compatibility/kernel_bridge.{h,c}
        │  calls
 OcarinaOs kernel: PMM/VMM, scheduler, shared PCI driver, VFS, serial
```
- **The bridge is the only shim file that includes OcarinaOs headers.** The kernel has its own `kmalloc(size)`,
  `kfree`, `virt_to_phys`, `phys_to_virt` and `pci_find_capability` with different signatures. Keeping the two header
  worlds apart, and renaming clashes in `linux.o`, means neither side has to rename anything.
- The bridge header uses only plain C types, because Linux's `<linux/types.h>` and the kernel's `<stdint.h>` disagree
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
  2. builds `struct pci_dev`s for the delegated PCI devices;
  3. starts the `linux-events` thread (timers, RCU callbacks, polled interrupts);
  4. runs the initcalls in level order, 0 to 7.
- `driver_register` and `device_add` match drivers to devices through the bus `match` and `probe` callbacks, as the
  Linux driver core does. On a match the shim logs `<bus> <device>: bound to driver <name>`.

### Delegation table
- Only PCI devices listed in `delegated_devices[]` (`pci.c`) become visible to Linux drivers. Today these are virtio-rng
  `1af4:1005` and `1af4:1044`.
- Without the table, upstream `virtio_pci` would claim virtio-net, virtio-blk and virtio-gpu, which have native
  OcarinaOs drivers.
- A native driver and a Linux driver never share a device.
- Adding a Linux driver means adding its device IDs here.

## How the shim maps onto OcarinaOs
| Linux API | OcarinaOs primitive | Notes |
|-----------|--------------------|-------|
| `kmalloc`, `kzalloc`, `krealloc`, `kmem_cache_*` (the 6.18 `*_noprof` entry points) | kernel slab heap (`heap_allocate`, tag `MEMORY_TAG_LINUX_COMPATIBILITY`) up to 2000 bytes with a 16-byte size header; larger requests are PMM blocks (`pmm_allocate_block`) | Memory is physically contiguous and DMA-capable, as in Linux, and shows up in the per-subsystem accounting ([memory.md](../memory.md)). `page_offset_base` and `phys_base` are set from the kernel's HHDM and load address, so `__pa`/`__va` work. |
| `vmalloc`, `vzalloc`, `kvmalloc` | same as `kmalloc` | Physically contiguous. A real vmap comes when a driver needs huge buffers. |
| `alloc_pages`, `__free_pages`, `page_address`, `struct page` | `pmm_alloc_contiguous` | `struct page *` is the upstream vmemmap arithmetic (`vmemmap_base + pfn`). It is never dereferenced. Stage 2 (TTM) needs a real `struct page` array. |
| `dma_alloc_coherent`, `dma_set_mask_and_coherent` | PMM pages, zeroed | Identity DMA, so bus address = physical address. Masks below 32 bits are refused. There are no bounce buffers and no IOMMU. |
| `ioremap`, `pci_iomap`, `ioread*`/`iowrite*` | `vmm_map_mmio` | Port-I/O cookies follow `lib/iomap.c` (`PIO_OFFSET` 0x10000). `iounmap` keeps the mapping, because the VMM has no unmap for MMIO. |
| PCI config access, BARs, `pci_enable_device`, `pci_set_master`, capabilities | shared PCI driver `hal/bus/pci` | Legacy config space only. Extended capabilities (≥ 0x100) report "absent" until H1 brings ECAM. |
| `pci_alloc_irq_vectors`, `request_irq` | INTx line from config space, polled | MSI and MSI-X return `-ENOSPC`, so drivers fall back to INTx, as on a machine without MSI. See "Interim interrupts". |
| `task_struct`, `kthread`-style tasks, `current`, `schedule`, `wake_up_process` | `process_create(PERSONALITY_KERNEL)` + `thread_create` (every kernel stack is 16 KiB, as Linux drivers expect) | A per-thread table in the bridge maps the scheduler thread to its `task_struct`. |
| `wait_queue_head`, `wait_event*`, `completion`, `mutex`, `rwsem` | thread block / wake on the scheduler, under the kernel lock | `wait_event` is upstream's macro; the shim implements `prepare_to_wait_event`, `__wake_up` and the sleeping locks. |
| `spinlock_t`, `rwlock_t` | upstream `CONFIG_SMP=n` versions | They only disable preemption/interrupts; the kernel lock gives the mutual exclusion. |
| RCU | `CONFIG_TINY_RCU`; `call_rcu` callbacks run on `linux-events` | Readers never sleep and no other Linux code runs while one is inside a read-side section, so `synchronize_rcu()` returns at once. |
| `jiffies`, `HZ`, `msleep`, `schedule_timeout`, `timer_list` | `tick_count` (10 ms units, derived from the system clock) | Timers run on the `linux-events` thread. |
| `udelay`, `ndelay` (`__udelay`, `__const_udelay`, `__ndelay`) | port `0x80` writes (about 1 µs each) | Short delays only, as in Linux. |
| `get_random_bytes`, `get_random_u32` | xorshift seeded from the TSC | Not cryptographic. Must be fed by a hardware RNG before WPA keys are generated (stage 3). |
| `workqueue_struct`, `queue_work`, `delayed_work` | one worker thread per queue, started lazily | Ordered and unbound queues share the same model. |
| `xarray`, `idr`, `ida`, scatterlists, bitmaps | upstream `lib/` files | Built unmodified. |
| `request_firmware` | VFS `vfs_open("/lib/firmware/<name>")` | See "Firmware". |
| `printk`, `dev_*`, `pr_*` | COM1 serial, prefix `[linux] ` | `%pV` and `%p` are supported. `KERN_*` levels are removed. |
| device model, devres, `kobject` | own lists | sysfs attributes are accepted and ignored until there is a `/sys`. |

### Interim interrupts
- Today the PIC delivers only the timer, keyboard and mouse. A device interrupt cannot reach a Linux handler yet.
- Until H1 merges IOAPIC/MSI routing, the `linux-events` thread calls each registered handler once per tick.
- A handler that returns `IRQ_NONE` costs only a status-register read. The virtio-pci handler reads the ISR register
  and returns `IRQ_NONE` when nothing is pending.
- The thread blocks when there are no timers and no handlers.
- This costs up to 10 ms of latency and some idle CPU. It is acceptable for the proof, but not for GPUs or Wi-Fi.

### Firmware
- `request_firmware(name)` reads `/lib/firmware/<name>` through the VFS. This is the same path and name scheme as Linux,
  so `linux-firmware` files can be used unchanged.
- `request_firmware_nowait` runs the load on `system_wq`.
- Today the VFS root is a ramfs filled from Limine modules, so files exist only if they are packed into the ISO.
- Firmware loads from disk once H5 brings ext4/FAT. Until then, ticket 1.4 packs firmware files as Limine modules.
- `linux-firmware` has its own per-file licenses. Like the kernel source, it is fetched at build time, only the files
  a driver needs, and is never committed.

## Proof: why virtio-rng, not bochs DRM
- **virtio-rng exercises the whole stage-1 surface with little code:**
  - PCI discovery, capability walk, BAR mapping;
  - two buses (PCI and virtio), with the upstream virtio-pci driver creating a child virtio device;
  - virtqueue DMA with coherent memory, interrupts, completions, workqueues, IDA and initcall ordering.
- **No native OcarinaOs driver uses that device.**
- **The virtio core is reusable.** Later Linux virtio drivers need it: virtio-input, virtio-snd, virtio-crypto.
- **bochs DRM (`drivers/gpu/drm/tiny/bochs.c`) was rejected for stage 1:**
  - It drives the same Bochs VBE device as the native `hal/display/bga.c`, which is the overlap the rules forbid.
  - It pulls in the DRM core, the KMS atomic helpers, fbdev emulation and the GEM VRAM helpers on TTM. That is the
    stage-2 surface, roughly 100k lines of upstream code, with no way to test the basics separately.

## Build and test
```bash
make linux-compatibility-fetch   # sparse, shallow, filtered clone of v6.18 into third_party/linux/source
make linux-compatibility-iso     # kernel + upstream objects -> third_party/linux/build/ocarina-linux-compatibility.iso
make test                         # smoke step 7 boots that ISO on q35 with -device virtio-rng-pci and checks the log
```
- **Fetch** (`upstream/fetch.sh`): `git clone --depth 1 --filter=blob:none --sparse` from the GitHub mirror, then
  `git sparse-checkout set` with `LINUX_UPSTREAM_SPARSE_PATHS`.
  - git.kernel.org does not support filtered clones; the full download is about 270 MB.
  - The checkout keeps the whole `include/` and `arch/x86/include/` trees (headers only; about 80 MB on disk) plus
    the `.c` files the build uses. Changing `LINUX_UPSTREAM_SPARSE_PATHS` widens the existing checkout; only a new tag
    clones again.
  - Patches in `kernel/linux_compatibility/upstream/patches/*.patch` are applied after the checkout. There are none
    today: all upstream files build unmodified.
- **Smoke step 7:**
  - It runs the test only if `third_party/linux/source/.fetched` exists. Otherwise it prints a `SKIP` line, so
    `make test` stays offline-safe.
  - Expected lines:
    - `[linux] driver compatibility layer (Linux 6.18 API)`
    - `pci 0000:00:03.0: bound to driver virtio-pci`
    - `virtio virtio0: bound to driver virtio_rng`
    - `hwrng virtio_rng.0: registered, read 16 random bytes: …`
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
- [ ] 1.3 **Real interrupts.** Needs H1 IOAPIC routing + MSI/MSI-X.
  - Route INTx and MSI vectors to `request_threaded_irq` handlers.
  - Implement `pci_alloc_irq_vectors` with MSI/MSI-X and `pci_irq_vector`.
  - Remove the per-tick polling.
  - Check: virtio-rng runs on MSI-X (`virtio_pci` logs no INTx fallback), and `linux-events` stays blocked when idle.
- [ ] 1.4 **Firmware files.**
  - Fetch the needed `linux-firmware` files at build time.
  - Interim: pack them as Limine modules under `/lib/firmware`. Final: load from the H5 root filesystem.
  - Check: a test driver loads a named file with `request_firmware`.
- [ ] 1.5 **Shared helpers from H3.**
  - Back the bridge's coherent DMA with `kernel/mm/dma.c` (`dma_allocate`, `dma_memory_barrier`).
  - Back `udelay` with `poll_delay_microseconds` (`hal/cpu/poll.h`).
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
  - `drivers/gpu/drm/ttm`.
- [ ] 2.2 **Shim API for that infrastructure:**
  - Locking and data structures: `ww_mutex`, `rbtree` + interval tree, `rhashtable`, real `struct page` array.
  - Memory: `vmap`/`vunmap`, PAT write-combining (`ioremap_wc`, `set_memory_wc`/`uc`, `pgprot_writecombine`),
    `dma_map_sg`/`sg_table`, `shmem_file_setup` for GEM.
  - Threads and time: `kthread_*`, `hrtimer` on the LAPIC timer, `pm_runtime` stubs.
  - Interfaces: `debugfs` stubs, `i2c_adapter` for DDC, backlight and hwmon registration.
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
- [ ] 3.1 **Networking surface in the shim:**
  - `sk_buff` (full API), `net_device` + `netdev_ops` bridged to the H4 network-interface layer, NAPI, `ethtool` stubs,
    `rfkill`, LED triggers as stubs.
- [ ] 3.2 **netlink.**
  - `genetlink` for nl80211 and rtnetlink, exposed to userspace as `AF_NETLINK` sockets (needs H5 sockets).
  - wpa_supplicant and iw need nl80211.
- [ ] 3.3 **Crypto.** mac80211 uses `crypto_aead` (CCMP/GCMP), `crypto_shash` (CMAC/GMAC) and `lib/crypto` (AES, ARC4,
  SHA). Build those `crypto/` and `lib/crypto/` files unmodified.
- [ ] 3.4 **Upstream `net/wireless` (cfg80211) and `net/mac80211`.**
  - Also needs `regulatory.db` from `wireless-regdb`, loaded through `request_firmware`.
- [ ] 3.5 **`mac80211_hwsim`, the QEMU test vehicle.** `drivers/net/wireless/virtual/mac80211_hwsim.c` creates virtual
  radios with no hardware.
  - Check 1 (in kernel): two radios register (`ieee80211 phy0`/`phy1`) and one scans the other's beacon.
  - Check 2 (with H5): hostapd on phy0, wpa_supplicant on phy1, and the station associates. This becomes a smoke step.
- [ ] 3.6 **Real drivers on real hardware:**
  - `iwlwifi` (Intel, MSI-X and `iwlwifi-*.ucode`);
  - `rtw88`/`rtw89` (Realtek);
  - `mt76` (MediaTek).

## Known limitations (stage 1)
- Interrupts are polled once per tick. There is no MSI/MSI-X and no extended config space (tickets 1.3, 1.6).
- `vmalloc` is physically contiguous. `struct page` is a handle, not a structure.
- `get_random_*` is not cryptographic yet.
- DMA is identity-mapped. Masks below 32 bits are refused. There is no IOMMU and no bounce buffering.
- `iounmap` leaves the mapping in place.
- Each workqueue has one worker. sysfs and uevents are accepted and dropped.
- Linux code runs on one CPU at a time (the kernel lock), even on an SMP machine.
- Linux module unload is not supported. Drivers are built in, and initcalls run once at boot.
