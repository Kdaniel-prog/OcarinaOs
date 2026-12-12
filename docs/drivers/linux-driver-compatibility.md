# Linux driver compatibility layer (phase H7)

OcarinaOs runs **unmodified Linux kernel drivers** through a shim. The shim implements the Linux in-kernel API on top of
OcarinaOs kernel services, in the same way FreeBSD's LinuxKPI does. This is how real GPUs (amdgpu, i915/xe, NVIDIA open
modules) and Wi-Fi (iwlwifi, rtw88/rtw89, mt76) will work. Writing those drivers from scratch is not realistic.

Status (stage 1): the shim exists in `kernel/linux_compatibility/`. Linux 6.12's virtio core, virtio-pci (modern) and
virtio-rng compile unmodified against it. They probe a QEMU `virtio-rng-pci` device and read random bytes through a
virtqueue. The proof runs in smoke step 7 (`make test`, after `make linux-compatibility-fetch`).

## Target Linux version
- **Linux 6.12 LTS**, tag `v6.12` (`LINUX_UPSTREAM_TAG` in `kernel/linux_compatibility/upstream/upstream.mk`).
- The shim follows that version's internal API. Linux has no stable in-kernel API, so one tag is pinned and the whole
  shim moves to a new tag in one step.
- kernel.org supports 6.12 until about December 2026. Stage 2 starts by moving to the newest LTS (6.18). Stage 1 uses
  only a small API surface, so that move is cheap now and gets more expensive with every driver added.

## Architecture
```
 upstream Linux driver (.c, unmodified)          third_party/linux/source/drivers/...   (fetched, never committed)
        │  #include <linux/...>
 shim headers                                   kernel/linux_compatibility/include/{linux,asm,xen}/
        │  calls
 shim implementation (Linux names)              kernel/linux_compatibility/*.c
        │  calls only linux_compatibility_* (stdint types)
 kernel bridge                                  kernel/linux_compatibility/kernel_bridge.{h,c}
        │  calls
 OcarinaOs kernel: PMM/VMM, scheduler, shared PCI driver, VFS, serial
```
- **The bridge is the only shim file that includes OcarinaOs headers.** The kernel already has global `kmalloc(size)`,
  `kfree`, `virt_to_phys`, `phys_to_virt` and `pci_find_capability`. Their signatures differ from Linux's. Keeping the
  two header worlds apart avoids clashes, so neither side has to rename anything.
- A name that exists in both worlds is a `static inline` in the shim header. It calls a `linux_compatibility_*`
  function, so the linker never sees two definitions. Examples: `kmalloc`, `kfree`, `pci_find_capability`.
- Build:
  - The shim is a static library, `kernel/linux_compatibility/linux_compatibility.a`. It is linked into every kernel.
  - With no Linux driver linked, `linux_compatibility_initialize()` only prints
    `[linux] driver compatibility layer: no Linux drivers built in`.
  - The default `make` never touches the network or `third_party/`.
- Compiler flags (`LINUX_COMPATIBILITY_BASE_CFLAGS` in the `Makefile`):
  - The flags follow Kbuild where it matters: `-std=gnu11 -fno-strict-aliasing -fno-common
    -fno-delete-null-pointer-checks -fno-strict-overflow -D__KERNEL__`, plus forced includes of `linux/kconfig.h` and
    `linux/compiler_types.h`.
  - Shim files also get `-Wall -Wextra`. They are part of the default build and count toward the `WARNING_LIMIT`
    ratchet. Today they add 0 warnings.
  - Upstream files get `-Wall` only. They build in the opt-in target, so their warnings are **not** counted by the
    ratchet. Today the only ones are three `-Wmaybe-uninitialized` in `virtio_ring.c`, which GCC also prints on Linux.
    Upstream code is never edited to silence a warning.
- `KBUILD_MODNAME` is the source file name with `-` replaced by `_`, as Kbuild does.

### Initialization
- `module_init`, `subsys_initcall` and the other initcall macros put entries into section `linux_compatibility_initcalls`.
- `kmain` calls `linux_compatibility_initialize()` (`module.c`). It does four things:
  1. Starts the system workqueues.
  2. Builds `struct pci_dev`s for the delegated PCI devices.
  3. Starts the `linux-events` thread.
  4. Starts a `linux-init` thread that runs the initcalls in level order, 0 to 7.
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
| `kmalloc`, `kzalloc`, `krealloc`, `kmem_cache_*` | slab classes 16–2048 bytes on PMM pages, read through the HHDM | Memory is physically contiguous and DMA-capable, as in Linux. Larger requests take whole pages. |
| `vmalloc`, `vzalloc`, `kvmalloc` | same as `kmalloc` | Physically contiguous. A real vmap comes when a driver needs huge buffers. |
| `alloc_pages`, `__free_pages`, `page_address`, `struct page` | `pmm_alloc_contiguous` | `struct page *` is a handle: `linux_compatibility_page_map + pfn`. It is never dereferenced. Stage 2 (TTM) needs a real `struct page` array. |
| `dma_alloc_coherent`, `dma_set_mask_and_coherent` | PMM pages, zeroed | Identity DMA, so bus address = physical address. Masks below 32 bits are refused. There are no bounce buffers and no IOMMU. |
| `ioremap`, `pci_iomap`, `ioread*`/`iowrite*` | `vmm_map_mmio` | Port-I/O cookies follow `lib/iomap.c` (`PIO_OFFSET` 0x10000). `iounmap` keeps the mapping, because the VMM has no unmap for MMIO. |
| PCI config access, BARs, `pci_enable_device`, `pci_set_master`, capabilities | shared PCI driver `hal/bus/pci` | Legacy config space only. Extended capabilities (≥ 0x100) report "absent" until H1 brings ECAM. |
| `pci_alloc_irq_vectors`, `request_irq` | INTx line from config space, polled | MSI and MSI-X return `-ENOSPC`, so drivers fall back to INTx, as on a machine without MSI. See "Interim interrupts". |
| `task_struct`, `kthread`-style tasks, `current`, `schedule`, `wake_up_process` | `process_create(PERSONALITY_KERNEL)` + `thread_create` (every kernel stack is 16 KiB, as Linux drivers expect) | A per-thread table in the bridge maps the scheduler thread to its `task_struct`. |
| `wait_queue_head`, `wait_event*`, `completion`, `mutex`, `rwsem` | thread block / wake on the scheduler | Built on Linux's own wait-queue logic. When H1 adds a kernel wait queue, the bridge calls it instead. |
| `spinlock_t`, `rwlock_t` | atomic test-and-set + `local_irq_save` | Already SMP-safe. Holders never sleep, as in Linux. |
| RCU | barriers | On a non-preemptive kernel, readers never sleep, so `synchronize_rcu()` only needs a barrier. It must become real RCU once the scheduler is preemptive or SMP. |
| `jiffies`, `HZ`, `msleep`, `schedule_timeout`, `timer_list` | `tick_count` (10 ms units, derived from the system clock) | Timers run on the `linux-events` thread. |
| `udelay`, `ndelay` | port `0x80` writes (about 1 µs each) | Short delays only, as in Linux. |
| `workqueue_struct`, `queue_work`, `delayed_work` | one worker thread per queue, started lazily | Ordered and unbound queues share the same model. |
| `xarray`, `idr`, `ida` | sorted arrays | Same API. Fine for the small ID counts drivers use. |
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
make linux-compatibility-fetch   # sparse, shallow, filtered clone of v6.12 into third_party/linux/source (about 60 files)
make linux-compatibility-iso     # kernel + upstream objects -> third_party/linux/build/ocarina-linux-compatibility.iso
make test                         # smoke step 7 boots that ISO on q35 with -device virtio-rng-pci and checks the log
```
- **Fetch** (`upstream/fetch.sh`): `git clone --depth 1 --filter=blob:none --sparse` from the GitHub mirror, then
  `git sparse-checkout set` with `LINUX_UPSTREAM_SPARSE_PATHS`.
  - git.kernel.org does not support filtered clones; the full download is about 270 MB.
  - Patches in `kernel/linux_compatibility/upstream/patches/*.patch` are applied after the checkout. There are none
    today: all 7 files build unmodified.
- **Smoke step 7:**
  - It runs the test only if `third_party/linux/source/.fetched` exists. Otherwise it prints a `SKIP` line, so
    `make test` stays offline-safe.
  - Expected lines:
    - `[linux] driver compatibility layer (Linux 6.12 API)`
    - `pci 0000:00:03.0: bound to driver virtio-pci`
    - `virtio virtio0: bound to driver virtio_rng`
    - `hwrng virtio_rng.0: registered, read 16 random bytes: …`
- **Adding an upstream driver:**
  1. Add its directory to `LINUX_UPSTREAM_SPARSE_PATHS`.
  2. Add its `.c` files to `LINUX_UPSTREAM_SOURCES`.
  3. Add its PCI IDs to `delegated_devices[]`.
  4. Implement the missing shim API until it links. The linker's undefined-symbol list is the to-do list.

## Licensing
- OcarinaOs is GPL-2.0-only, the same as Linux (owner decision, 2026-12-12; see `LICENSE`). Linking GPLv2 Linux drivers
  into the kernel is therefore allowed.
- The shim is OcarinaOs code under the same license. Its headers re-declare the Linux API (names, struct layouts the
  drivers use, macros). They are written for OcarinaOs, not copied from Linux.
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
- [ ] 1.7 **Move to the newest LTS (6.18).** Re-run the proof.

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
- DMA is identity-mapped. Masks below 32 bits are refused. There is no IOMMU and no bounce buffering.
- `iounmap` leaves the mapping in place.
- Each workqueue has one worker. sysfs and uevents are accepted and dropped.
- RCU is barrier-only and correct only while the scheduler is cooperative.
- Linux module unload is not supported. Drivers are built in, and initcalls run once at boot.
