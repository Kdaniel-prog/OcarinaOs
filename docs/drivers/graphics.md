# Graphics on the OcarinaOs kernel

## Firmware display and optional Mesa live image

`make graphics-iso` builds `ocarina-graphics.iso`. Use the normal boot entry with at least 2 GiB of RAM.
This live image mounts the Mesa runtime as boot modules. Safe mode, recovery and the standard installer
keep the minimal runtime. The package builder uses Ubuntu x86-64 packages cached by apt.

VirtIO-GPU has first priority. Without it, `kernel/drm/mode_setting/drm_firmware.c` uses the 32-bit boot framebuffer
as one fixed-mode DRM card. A KMS client can allocate GEM dumb buffers, map them, set the CRTC and
flip pages. DIRTYFB copies only visible damaged rows across scatter-gather runs. Closing the active
framebuffer restores the saved console. Legacy flips are immediate CPU copies; nonblocking atomic commits wait
for the next software frame (see [Display timing](#display-timing-and-hotplug)).
No render node is advertised for this driver. The PCI inventory includes secondary laptop GPUs,
but firmware scanout has no reliable PCI parent. It cannot switch GPUs or drive additional monitors.
The existing /dev/fb0 read header stays compatible with the compositor. Linux FBIOGET_FSCREENINFO
and FBIOGET_VSCREENINFO return pitch, size and XRGB layout without disclosing physical addresses.

`make test-graphics` boots standard VGA without an auxiliary disk. The guest checks KMS, Linux fbdev,
the Vulkan driver entry points and GLES/Vulkan triangle readback. The image includes Mesa RADV
(radeon), NVK (nouveau), Intel ANV and HasVK, Venus and Lavapipe. A loadable userspace driver
still needs its matching kernel interface and firmware for hardware rendering. AMD, NVIDIA and
Intel native acceleration remain open. NVK uses the nouveau interface and will not work with the
NVIDIA proprietary kernel ABI alone.

## VirtIO-GPU and the DRM ABI

QEMU uses `-vga virtio` for 2D and `-device virtio-vga-gl` for 3D. Step 13 exercises virgl
and, on supported hosts, Venus.

```
Mesa (virgl Gallium driver, venus Vulkan driver)   compositor / KMS clients
        │ DRM_IOCTL_VIRTGPU_*                            │ DRM_IOCTL_MODE_*
        ▼                                                ▼
/dev/dri/renderD128 ─────────── kernel/drm ─────────── /dev/dri/card0
   drm.c         core: drm_device, nodes, one drm_file per open file, ioctl dispatch, events
   drm_gem.c     GEM objects (reference counted), per-file handles, mmap offsets, PRIME
   drm_mode.c    KMS: per-output CRTCs, encoders, connectors and planes, dumb buffers, framebuffers
   drm_virtgpu.c the virtio-gpu DRM driver: drm_driver_t table, driver ioctls, object callbacks
        │
kernel/drivers/gpu/virtio/virtio_gpu.c   control queue on kernel/hal/bus/virtio.c, 2D + virgl 3D commands
```

## VirtIO-GPU driver (`kernel/drivers/gpu/virtio/virtio_gpu.c`)
- **Transport:** the shared modern virtio-pci transport `kernel/hal/bus/virtio.c` (common, notify, ISR and device-config
  regions, split queues, MSI-X or INTx), like virtio-blk, virtio-net and virtio-snd. The driver itself only reads the
  shared-memory capability with id `VIRTIO_GPU_SHM_ID_HOST_VISIBLE`. There is no legacy transport. Only the control
  queue is set up (at most 64 entries).
- **Host-visible memory:** with `hostmem=` QEMU exposes a BAR window. The driver records its physical range but does
  not map it in the kernel; only userspace maps blobs placed in it (`[VGPU] ... host-visible memory` at boot).
- **Features:** `VIRTIO_F_VERSION_1` and `VIRTIO_RING_F_INDIRECT_DESC` are required (QEMU offers both by default);
  `VIRTIO_GPU_F_VIRGL`, `F_EDID`, `F_RESOURCE_BLOB` and `F_CONTEXT_INIT` are used when the device offers them.
- **Boot:** queries capsets (virgl only), all scanouts and the first EDID physical size. Then it creates
  resource 1, backs it with the firmware (GOP) framebuffer and scans it out. The resource is `pitch / 4` pixels wide,
  so host strides match the guest pitch.
- **Commands:** `RESOURCE_CREATE_2D/3D`, `RESOURCE_ATTACH_BACKING` (one entry per run; the entry table follows the command in single pages of 256 entries, one descriptor each, as in Linux), `RESOURCE_UNREF`,
  `SET_SCANOUT`, `TRANSFER_TO_HOST_2D`, `RESOURCE_FLUSH`, `GET_CAPSET_INFO`, `GET_CAPSET`, `GET_EDID`,
  `CTX_CREATE/DESTROY`, `CTX_ATTACH/DETACH_RESOURCE`, `TRANSFER_TO_HOST_3D`, `TRANSFER_FROM_HOST_3D`, `SUBMIT_3D`,
  `RESOURCE_CREATE_BLOB` (guest memory entries like attach), `RESOURCE_MAP_BLOB`, `RESOURCE_UNMAP_BLOB`.
- **Commands in flight:** up to 16 at once (fewer if the queue is smaller), one per command slot. A slot owns ring
  descriptor *i* and one page, allocated on first use: a 64-entry indirect descriptor table, the command (up to
  512 bytes) and the response. Every command is a single `VIRTQUEUE_DESCRIPTOR_INDIRECT` descriptor pointing at the
  slot's table; a chain longer than 64 entries gets its own table (at most 1024 entries, QEMU's `VIRTQUEUE_MAX_SIZE`).
  Data that may exceed a page travels in single pages, one descriptor each: memory-entry tables, capset responses and
  `SUBMIT_3D` command streams (one descriptor per staging run). So no command needs more than a few contiguous pages.
  A thread without a free slot sleeps on the slot wait queue.
- **Completion:** only by interrupt (MSI-X entry 0, or INTx checked through the ISR), never by polling. The interrupt
  handler drains the used ring under `queue_lock` and marks each finished slot, whoever submitted it, then wakes the
  completion wait queue; a waiter drains too before it sleeps (`[VGPU] control queue completes through MSI-X, 16
  commands in flight`). A command not answered within 30 s marks the device failed; its slot and pages are never
  reused, because the device may still write them.
- **Locks** (no kernel lock, see [Locking](#locking)): `queue_lock` (spinlock, interrupts off) over the control ring's
  available and used indexes, each slot's `completed` and `fence_id` and the fence counter; `slot_lock` (spinlock) over
  the free slot list; `cursor_lock` (sleep lock) over the one cursor command. A thread waits for a slot or a completion
  on a wait queue, never under a spinlock; resource ids come from an atomic counter.
- **Fences:** 3D transfers and `SUBMIT_3D` carry `VIRTIO_GPU_FLAG_FENCE` and a rising fence id. The device answers a
  fenced command only after the fence has signalled, so these calls return with the work done. A fence is pending
  exactly while the slot that carries it is in flight (`virtio_gpu_fence_signalled`, at most 16 slots to check), so
  `VIRTGPU_WAIT` reports a buffer busy while another thread's transfer or submission using it runs. Asynchronous
  fences per ring are ticket GFX-3.

The second virtqueue carries UPDATE_CURSOR and MOVE_CURSOR. A 64×64 ARGB image is uploaded
through a temporary 2D resource before the cursor queue consumes the update. Positions go to the
host as signed values, so the cursor can leave the screen at the left and top edges. The DMA command
page stays allocated if the device times out. The firmware backend has no cursor queue.

Display changes arrive as virtio configuration interrupts: the transport gives them MSI-X entry 1
(INTx: the ISR configuration bit), like Linux `virtio_pci`, so queue interrupts never read the ISR.
The handler only wakes the DRM display worker, which reads `events_read` and reprobes the outputs.

## Linux's DRM through the driver shim (`ocarina.drm=linux`, GPU-1)
`kernel/drm` is the default DRM implementation. Booting with `ocarina.drm=linux` (`ocarina-linux-graphics.iso`)
gives virtio-gpu to Linux 6.18's own DRM core and `virtio_gpu` driver instead, run unmodified through the driver
shim; they make `/dev/dri/card0` and `renderD128`, with their class devices in `/sys` below the PCI function. That
path does KMS (connector probe, dumb buffers, `SETCRTC`, `DIRTYFB`, page flips with events, `CLOSEFB`, the legacy
cursor and the cursor plane), checked in smoke step 7, where a second boot runs the same KMS checks on Linux's `bochs`
driver (QEMU's standard VGA, dumb buffers in VRAM through TTM) and a third boot checks PRIME render offload between two
cards, `virtio_gpu` rendering and `cirrus-qemu` displaying ([details](linux-driver-compatibility.md#prime-render-offload)). Unmodified Mesa renders on it too: virgl OpenGL ES and
Venus Vulkan with blob resources in the host-visible region (smoke step 13). Linux's `virtio_gpu` exposes no overlay
plane, so the compositor must not rely on one there. Its files run without the kernel lock: every entry into Linux
code takes the shim's Linux lock, which serializes it ([threads](linux-driver-compatibility.md#threads-and-the-linux-lock));
step 7 runs the 4-thread race check on it too. Making it the default and removing `kernel/drm` is the rest of GPU-1
([linux-driver-compatibility.md](linux-driver-compatibility.md#gpu-driver-infrastructure)).

## DRM device and driver (`kernel/drm`)
Like Linux, the core works on a `drm_device_t` (the driver, the current master and the `GET_MAGIC` token map) and
reaches the GPU only through the driver's `drm_driver_t` table (`kernel/drm/drm_private.h`, Linux `struct drm_driver`):
name, date, description and version for `VERSION`; the driver ioctls, indexed by `number - DRM_COMMAND_BASE`;
`probe`; the `/sys` parent device; the preferred display; file open and release; resource ids; dumb-buffer creation;
object backing, open, close and free; scanout and framebuffer flush; the boot framebuffer's resource. Core ioctls sit
in a table indexed by number too, so the lookup is O(1). `drm_virtgpu.c` provides the only driver, `virtgpu_driver`.

## DRM device nodes
`devfs_init` calls `drm_create_device_nodes`, which probes the drivers; when one finds its device, it creates
`/dev/dri/card0` (primary) and `/dev/dri/renderD128` (render).
Both share one vnode op table. Its `open` operation (called once per open file description, not for `O_PATH`) gives
the open file its own `drm_file` and DRM file operations, like Linux `drm_open`; their release frees the `drm_file`
state and then calls `vnode_file_release`. Page-flip events wake the file's own wait queue, which `poll` registers. Render nodes reject
non-render ioctls with `-EACCES`, as Linux does.
The ioctl path copies arguments like Linux `drm_ioctl`: it matches the ioctl by number, copies in/out the size encoded
in the user's request and zero-fills the rest. Older and newer struct sizes (for example the 32/40/64-byte
`drm_virtgpu_execbuffer`) therefore all work. Struct layouts and numbers live in `kernel/drm/drm_uapi.h`.

### Coverage
| ioctl | Status | Notes |
|-------|--------|-------|
| `VERSION` | ✅ | `virtio_gpu` 0.1.0, desc `virtio GPU`, like Linux |
| `GET_CAP` | ✅ | dumb buffers, PRIME import/export, monotonic timestamps, 64×64 cursor size; no async flip, modifiers or syncobj |
| `SET_CLIENT_CAP` | 🟡 | stereo 3D, aspect ratio, per-file universal planes, atomic KMS and `CURSOR_PLANE_HOTSPOT` (atomic clients only, like Linux) |
| `SET_MASTER`, `DROP_MASTER` | ✅ | Linux `drm_auth.c` rules: the first `card0` file is master; `SET_MASTER` is `-EBUSY` while another file is master; both need root or a file that was master before, opened by the same process (`-EACCES`); `DROP_MASTER` by a non-master is `-EINVAL`; closing the master's file frees the role. `SETCRTC`, `PAGE_FLIP` and `DIRTYFB` from a non-master return `-EACCES` |
| `GET_MAGIC`, `AUTH_MAGIC` | ✅ | one token per `card0` file; only the master authenticates it, once (`-EINVAL` after). No ioctl is gated on authentication |
| `MODE_CREATE_LEASE`, `LIST_LESSEES`, `GET_LEASE`, `REVOKE_LEASE` | ❌ | `-EOPNOTSUPP` (master-only ones `-EACCES` for others) |
| `GEM_CLOSE` | ✅ | |
| `PRIME_HANDLE_TO_FD`, `PRIME_FD_TO_HANDLE` | 🟡 | dma-buf fd is a mappable vnode; it holds one GEM reference while any fd or mapping of it exists, like a Linux dma-buf file |
| `MODE_GETRESOURCES`, `GETCONNECTOR`, `GETENCODER`, `GETCRTC` | ✅ | up to 16 VirtIO outputs, one fixed firmware output. Framebuffer IDs start at 16 |
| `MODE_SETCRTC` | ✅ | any mode that fits the framebuffer; `fb_id = -1` keeps the current one; mode-less call disables |
| `MODE_CREATE_DUMB`, `MAP_DUMB`, `DESTROY_DUMB` | ✅ | 32 bpp only (like virtio-gpu), 2D resource `B8G8R8X8`; like Linux, only the pitch and object size limit the dimensions |
| `MODE_ADDFB`, `ADDFB2`, `RMFB` | ✅ | `XRGB8888`, `ARGB8888`, offset 0, no modifiers |
| `MODE_PAGE_FLIP` | ✅ | completes immediately; `DRM_MODE_PAGE_FLIP_EVENT` queues a `drm_event_vblank` read from the fd |
| `MODE_DIRTYFB` | ✅ | transfers the damaged clips to the host and flushes them (needed for front-buffer rendering) |
| `VIRTGPU_GETPARAM` | ✅ | `3D_FEATURES`, `CAPSET_QUERY_FIX`, `RESOURCE_BLOB`, `HOST_VISIBLE`, `CONTEXT_INIT`, `SUPPORTED_CAPSET_IDs`; `CROSS_DEVICE` reports 0 |
| `VIRTGPU_GET_CAPS` | ✅ | fetched from the host on every call |
| `VIRTGPU_RESOURCE_CREATE`, `RESOURCE_INFO`, `MAP` | ✅ | 3D resource with virgl, otherwise 2D with Linux's 2D restrictions |
| `VIRTGPU_EXECBUFFER` | 🟡 | `FENCE_FD_OUT` returns an always-signalled fence fd (`SYNC_IOC_MERGE` of two gives another one); `FENCE_FD_IN` accepts only those; `RING_IDX` checked against `NUM_RINGS`; each submission (up to 1 MiB) is staged in its own scatter-gather page runs, so no contiguous block is needed; no syncobjs |
| `VIRTGPU_WAIT` | ✅ | `EBUSY` while a transfer or submission that uses the buffer is still in flight on another thread |
| `VIRTGPU_TRANSFER_TO_HOST`, `TRANSFER_FROM_HOST` | ✅ | fenced 3D transfers; 2D transfer without virgl, like Linux |
| `VIRTGPU_CONTEXT_INIT` | 🟡 | capset id, ring count accepted; ring polling and debug name ignored. Venus contexts (capset 4) run in step 13 |
| `VIRTGPU_RESOURCE_CREATE_BLOB` | 🟡 | `BLOB_MEM_GUEST`, `HOST3D`, `HOST3D_GUEST`; flags `USE_MAPPABLE`, `USE_SHAREABLE` (`USE_CROSS_DEVICE` → `-EINVAL`); the optional command stream is submitted first, as in Linux. Venus (`HOST3D`) runs in step 13 |
| `MODE_GETPLANERESOURCES`, `GETPLANE`, `SETPLANE` | 🟡 | per head a full-screen primary, a software XRGB overlay and, on VirtIO, a 64×64 ARGB cursor plane. As in Linux 6.8, atomic clients see the cursor plane only after `CURSOR_PLANE_HOTSPOT`. Integer source offsets, no scaling |
| `MODE_GETFB`, `GETFB2` | ✅ | the master receives a fresh handle for GEM-backed buffers. Other clients and the boot buffer return metadata only |
| `MODE_GETPROPERTY`, `OBJ_GETPROPERTIES`, mode blob creation, lookup and destruction | 🟡 | type, plane geometry, FB_ID, CRTC_ID, HOTSPOT_X/Y (cursor plane), ACTIVE and MODE_ID. Up to 64 user mode blobs across clients |
| `MODE_ATOMIC` | 🟡 | any number of outputs per transaction, all or nothing: connector, CRTC, primary, overlay and cursor plane. TEST_ONLY, ALLOW_MODESET, NONBLOCK (applied at each output's next frame start, one commit in flight per CRTC) and one flip event per CRTC |
| `MODE_CURSOR`, `MODE_CURSOR2` | 🟡 | VirtIO cursor queue only |
| `WAIT_VBLANK` | 🟡 | software frame clock per output from the mode timing, relative and absolute waits, per-output events, NEXTONMISS; no `CRTC_GET_SEQUENCE`/`CRTC_QUEUE_SEQUENCE` |
| `MODE_CLOSEFB` | ✅ | gives up the ID; planes and queued commits keep showing the framebuffer until they switch away, like Linux |
| syncobj ioctls | ❌ | missing |

### Objects, files and locking
Like Linux (`drm_file.c`, `drm_gem.c`, `drm_prime.c`, `virtgpu_ioctl.c`):
- **One `drm_file` per open file** (`dup` and `fork` share it): its GEM handle table, virgl context, event queue and
  framebuffers. Two `open()` calls in one process are two clients with separate handle numbers. A running ioctl holds
  the `drm_file` active (an atomic count), so closing the descriptor in another thread cannot free it mid-call. When the last user goes
  (`close`, process exit), its framebuffers are removed, its handles dropped, its context destroyed (the host drops the
  context's resources, so no detach commands are sent) and the boot framebuffer comes back if the CRTC was left
  disabled (Linux fbdev restore). The small struct itself stays until the objects it created are gone, because they
  are charged to it.
- **GEM objects** are zeroed guest pages in scatter-gather runs of up to 2 MiB (halved when memory is fragmented,
  `kernel/mm/physical/page_runs.c`, like a Linux `sg_table`: the runs live in page-sized chunks and a binary search finds the run
  of a page) plus one host resource; `mmap` maps them page by page, only `MAP_SHARED` and never past the object's size (`EINVAL`), with a reference count:
  every handle, framebuffer, dma-buf file, mapping and running ioctl holds one. Host blobs (`BLOB_MEM_HOST3D`) have no
  guest pages; a mappable one gets a range in the host-visible region from `kernel/lib/data_structures/range_allocator.c` (holes in an
  augmented AVL tree, lowest fit in O(log n), like `drm_mm`), and `RESOURCE_MAP_BLOB` places it there before the
  object gets a handle. The range is given back after `RESOURCE_UNMAP_BLOB` has completed.
- **Handles and ids** live in `kernel/lib/data_structures/id_table.c`, a radix tree of 64-slot nodes that hands out the lowest free id
  like Linux `idr` (O(log64 n), memory proportional to the ids in use): handles per file; objects, framebuffers
  (from 16) and virgl context ids (one per file, from 1) per device.
- **mmap:** `MAP_DUMB` / `VIRTGPU_MAP` return the fake offset `object id << 32`. `mmap` on the DRM fd calls
  `mmap_redirect` with the open file: an unknown offset is `EINVAL`, an object the file holds no handle to is `EACCES`
  (Linux `drm_vma_node_is_allowed`). Otherwise the object's dma-buf vnode comes back with a reference that lasts until
  the new region holds its own. Like Linux's `drm_gem_vm_open`, a mapping keeps the object (and its host-visible
  range) alive until `munmap`. The dma-buf vnode holds one GEM reference while anything references it (open files,
  mappings) and drops it in its `release` operation. Each mapped guest page also gets a page reference, which the
  unmap drops ([../linux-abi.md](../kernel/linux-abi.md)).
- **Sharing between files** goes only through PRIME: `PRIME_HANDLE_TO_FD` exports the object's dma-buf node, and
  `PRIME_FD_TO_HANDLE` gives the importing file its own handle (the same one again if it already holds the object).
  There is no flink (`GEM_OPEN`), so there are no global names.
- **Limits per file:** at most 65536 objects created and 65536 handles held, guest memory up to half of RAM, objects
  of 1 byte to 4 GiB - 4 KiB (virtio memory entries carry 32-bit lengths). QEMU accepts at most 16384 memory entries
  per resource, which a 512 MiB object meets even when built only from 64 KiB holes. `EXECBUFFER` takes at most 65536 handles,
  `CONTEXT_INIT` at most 4 parameters and `SETCRTC` at most 1 connector (`-EINVAL`, as Linux).
- **Sleeping commands:** virtio-gpu commands sleep on the queue interrupt, and ioctls of other threads run meanwhile on
  other CPUs, so every "look up, sleep, use" goes through a reference, and tables change before a command sleeps:
  - a new handle is reserved empty while the context attach sleeps (Linux `drm_gem_handle_create_tail`), so nobody
    can close or use a half-made handle;
  - `GEM_CLOSE` removes the handle first, so a second close of the same handle fails with `EINVAL`;
  - an object leaves the object table in the same step its last reference goes, before the host commands of its
    release sleep, so `mmap` can never bring it back;
  - the per-file `context_lock` (sleep lock) serialises virgl context creation and `CONTEXT_INIT`;
  - the device `mode_lock` (sleep lock) covers the CRTC and framebuffers in `SETCRTC`, `PAGE_FLIP`, `DIRTYFB`, `RMFB`
    and the release of a file, like Linux's modeset locks. Several commands may be in flight under them, from
    different files and threads.
- **Events:** `read` blocks for a page-flip event unless `O_NONBLOCK`; a buffer too small for one event reads 0, as in
  Linux. A full event queue (8 events) fails `PAGE_FLIP` with `ENOMEM` instead of losing the event. Timestamps use
  `CLOCK_MONOTONIC`.
- **virgl contexts** are created lazily, as in Linux: on the first handle, transfer or submission, or by `CONTEXT_INIT`.
  The first handle for a resource attaches it to the file's context. The last close detaches it.

### Locking
`/dev/dri/card0`, `renderD128` and `/dev/fb0` run `read`, `poll` and `ioctl` without the kernel lock on every CPU at
once (`lock_free` in their file operations, which covers `ioctl` too, KLOCK-1 stage 7 in
[../kernel/scheduler.md](../kernel/scheduler.md#removing-the-kernel-lock-klock-1)). Nothing in `kernel/drm` or the virtio-gpu
driver relies on the kernel lock or on "nothing else runs". The locks, outermost first:
| Lock | Kind | Guards |
|------|------|--------|
| `mode_lock` (`drm_mode.c`) | sleep lock | CRTCs, planes, framebuffers and their table and counts, mode blobs, queued commits, vblank requests; also the reservation of events (see below) |
| `master_lock` (`drm_device`) | sleep lock | the master, `was_master`, `magic_map` and each file's `magic` (Linux `master_mutex`); the ioctl permission check reads the master atomically |
| `handle_lock` (per file) | sleep lock | one handle change of the file at a time, held across the driver's `object_open` / `object_close`, so the first handle of an object attaches it to the context and the last one detaches it in order |
| `context_lock` (per file) | sleep lock | virgl context creation and `CONTEXT_INIT`; `context_created` is then read atomically |
| `object_lock` (`drm_gem.c`) | spinlock | the device's object table, every file's handle table, the handle links and `dma_buf_holds_reference` (Linux `table_lock`, `object_name_lock`) |
| `event_lock` (per file) | spinlock | the event ring and its reservations |
| `context_id_lock`, `host_visible_lock` (`drm_virtgpu.c`) | spinlocks | virgl context ids; the host-visible range allocator |
| `queue_lock`, `slot_lock` (`virtio_gpu.c`) | spinlocks | see the virtio-gpu driver above |
- **Reference counts are atomic.** A GEM object's last reference goes under `object_lock` together with its id
  (Linux `kref_put_lock`), and lookups by handle or mmap offset take their reference under the same lock, so no lookup
  revives a dying object. `drm_file` references, active counts and the per-file object and memory charges are atomic;
  a create counts itself before it checks the limit, so two threads cannot both take the last slot.
- **dma-buf node:** it holds one GEM reference while anything references it; `dma_buf_holds_reference` (under
  `object_lock`) says whether it does, so a node released and referenced again on two CPUs gives back exactly one.
- **Events:** only paths under `mode_lock` queue or reserve events, so room seen there stays (readers only add room);
  `read` copies whole events into its kernel buffer under `event_lock` and never copies to user memory under it.
- **Lists to user memory** (`GETRESOURCES`) are read in batches of 32 under `mode_lock` and stored after it is dropped.
- **PRIME and fences** look descriptors up with a reference (`drm_file_descriptor_vnode`) and install them in a
  referenced table, because `close_range` may unshare it meanwhile.
- **`/dev/fb0`** reads only the boot framebuffer's fixed address and size, so it needs no lock (its file position has
  none, as Linux character devices).
- **Still under the kernel lock:** `open` of the nodes (VFS path lookup, stage 6), `mmap` (stage 4/5), the last
  `close` of a file (`open_file_release`), growing a descriptor table during a PRIME export, and the kernel threads (display worker), which start with it but do not rely
  on it.
- **Race check:** `drm_test` starts 4 threads on one card0 file that create, map, fill, PRIME-export and re-import,
  verify and close 64 buffers each (`[drm-test] 4 threads raced GEM create, map, PRIME and close on one file, contents
  intact`, smoke step 3 with 4 CPUs, and on Linux's DRM in step 7).

## Device discovery (libdrm, Mesa)
libdrm finds the GPU without udev: `drmGetNodeTypeFromFd` checks `st_rdev`, and `drmGetDevices2` walks `/sys`.
- `card0` and `renderD128` report `st_rdev` 226:0 and 226:128 (`vnode_t.represented_device`, Linux's
  `new_encode_dev` packing; `stat` and `statx` fill it).
- `drm_create_device_nodes` adds the Linux layout through `kernel/vfs/pseudo_filesystems/sysfs/sysfs.c` ([../filesystems.md](../kernel/filesystems.md#sysfs)):
  the PCI function `/sys/devices/pci0000:00/0000:BB:DD.F` (`vendor`, `device`, `subsystem_*`, `revision`, `class`,
  `uevent`, `driver` → `virtio-pci`, `subsystem` → `/sys/bus/pci`), its child `virtio0` (bus `virtio`, driver
  `virtio_gpu`) and `virtio0/drm/{card0,renderD128}` with `dev`, `uevent`, `device` and `subsystem`, plus the links
  `/sys/dev/char/226:{0,128}` and `/sys/class/drm/{card0,renderD128}`.

## Mesa
- **virgl (OpenGL), works:** Mesa's `virtio_gpu` Gallium driver opens `renderD128`, reads `VIRTGPU_GETPARAM` and
  `GET_CAPS` (capset 2, virgl2), creates resources with `RESOURCE_CREATE` and sends Gallium command streams with
  `EXECBUFFER`. It synchronises with `WAIT` and fence fds. Step 13 runs unmodified Ubuntu 24.04 Mesa (25.x) through
  glvnd and EGL surfaceless: `GL_RENDERER: virgl (...)`, and a triangle read back with `glReadPixels`.
- **venus (Vulkan):** `CONTEXT_INIT` with capset 4, `RESOURCE_CREATE_BLOB`, host-visible memory and
  `RESOURCE_MAP_BLOB`, `mmap` of host blobs. Step 13 runs unmodified Mesa's Venus ICD and reads back a Vulkan
  triangle (`Virtio-GPU Venus (llvmpipe ...)` on the WSL2 host). The host needs QEMU 9.2+ with `venus=true` and virglrenderer 1.0+ built with Venus and its render server (`virgl_render_server`); `/dev/udmabuf`
  is not needed while virgl is on. The WSL2 test host runs QEMU 11.1 and virglrenderer 1.3 built from source into
  `/usr/local` (Ubuntu 24.04 ships QEMU 8.2 and a virglrenderer without the render server). A fence-only
  `SUBMIT_3D` (size 0) sends no data descriptor, as Linux does: QEMU rejects zero-sized buffers. This is the path to
  DXVK/VKD3D games.

## Testing
`make test` steps 3 and 5 ([../testing.md](../testing.md)) run `distribution/userspace/drm_test` (started at boot from the `drm_test`
Limine module, found by name so the fixed module indices stay untouched):
- On `-vga virtio`: `VERSION`, `GETRESOURCES`, `GETCONNECTOR`, `GETENCODER`, `GETCRTC`, two dumb buffers mapped and
  drawn, `ADDFB`, `SETCRTC`, `DIRTYFB`, `PAGE_FLIP` with an event read back through `poll` + `read`, restore of the
  original CRTC, `RMFB`, `DESTROY_DUMB`. Then a second open file of `card0` must get `ENOENT` from `MAP_DUMB`,
  `EACCES` from `mmap` and `EINVAL` from `GEM_CLOSE` for the first file's buffer, and must see the buffer after a
  PRIME export and import (same fake offset, same pixels).
- On `-device virtio-vga-gl -display sdl,gl=on` with `SDL_VIDEODRIVER=offscreen` (headless; works in WSL2 through
  WSLg's GL): `GETPARAM`, `GET_CAPS` (virgl2), `RESOURCE_CREATE` (3D), `EXECBUFFER` with a virgl NOP and an out-fence,
  `TRANSFER_TO_HOST` (3D), `WAIT`, `GEM_CLOSE`. The kernel logs `[VGPU] virgl 3D enabled` and `[DRM] 3D context 1 created`
  (the context of the first open file, created with its first dumb buffer).
  `-display egl-headless` does not work in WSL2 (no DRM render node on the host).
`make run-uefi-3d` opens a window with virgl enabled.

Step 13 boots `virtio-vga-gl,hostmem=256M` with a Mesa disk (`tools/test/graphics/make_mesa_disk.sh`): MSI-X completion,
the host-visible region, Mesa's virgl driver chosen through `/sys` discovery, and the GLES triangle
(`tools/test/graphics/mesa_gles_test.c`). With a Venus-capable QEMU it boots `blob=true,hostmem=1G,venus=true` instead and
also requires `tools/test/graphics/mesa_vulkan_test.c` to find `Virtio-GPU Venus` and read back its triangle.

`tools/test/common/drm_thread_stress.h` races 4 threads on one DRM file: two `GEM_CLOSE` the same handle (exactly one
succeeds, the other gets `EINVAL`) while two `mmap` it (success, `EINVAL` or `EACCES`), and each creates, maps,
exports and destroys its own buffers. Step 10 runs it for 100 rounds on 4 CPUs in its own boot
(`tools/test/graphics/drm_stress_test.c`, 2 GiB, `virtio-vga,max_hostmem=4G`). The same boot then fragments memory: it fills
all but 96 MiB of free RAM with 64 KiB dumb buffers from several `card0` files (one 16-page buddy block each), frees
every other one, creates one 8192x16384 (512 MiB) dumb buffer, writes its first, middle and last page through one
mapping and reads them back through a second one (`OCARINA-DRM-FRAGMENTED-OK`). Step 9 runs the thread stress on
4 CPUs too, where a forked child that opens `card0` itself also gets `EACCES` for the parent's offset and memory must
return to its baseline afterwards.

Untested: `RING_IDX`, `TRANSFER_FROM_HOST`, EDID sizes, INTx completion.

The Wayland compositor is the everyday KMS client ([compositor.md](../desktop/compositor.md#output)): on virtio-gpu it
holds DRM master and draws straight into a dumb buffer: one buffer updated with `DIRTYFB` while frames are sparse,
a second one flipped with nonblocking atomic commits while they come back to back (the first commit with
`ALLOW_MODESET`). It moves the pointer on the cursor plane and reprobes the connectors on the card's `HOTPLUG=1`
uevent. On the firmware scanout it keeps using `/dev/fb0` while that works. At boot `drm_test` opens `card0` first and
is master until it exits; init starts the compositor only after that (`after=drm_test`, `ready=exit`), so the UEFI
boot of `make test` step 3 checks both (`[wayland] KMS: DRM master acquired` after the `drm-test` lines). Step 29
boots the compositor alone on virtio-gpu: KMS output, cursor plane, an idle desktop that presents no frame, and a QMP
screendump of the scanout. The kernel keeps no RAM copy of the console for virtio-gpu: the boot framebuffer it can
fall back to is the card's VGA memory, so there is nothing to free once the compositor is master (only the firmware
`simpledrm` driver saves the console in RAM while a client's buffer is shown, and the compositor leaves that card to
`/dev/fb0`). A console resize through QEMU's D-Bus display (`SetUIInfo` on `Console_0`) changes the preferred mode;
the compositor follows with a new buffer and `[wayland] output 1024x768 on /dev/dri/card0 (KMS)` (checked by hand).

GPU test profiles, synthetic devices, VFIO passthrough of real cards and the AMD/NVIDIA/Intel compatibility matrix:
[gpu-testing.md](gpu-testing.md). Every boot logs one `[GPU]` line per display adapter
(`kernel/drivers/gpu/gpu_identification.c`).

## Limits
- One seat: no logind-style seat switching or master revocation on VT switch (GFX-1).
- A command that times out (30 s) disables the device; there is no device reset (GFX-3).
- No physical retrace interrupt, gamma control or hardware overlay.
- `/sys` holds only the GPU's entries; the rest of COMPAT-2 (other devices, uevents) is open.

## Atomic KMS regression test

Run `make iso` followed by `bash tools/test/graphics/drm_kms.sh`. The test adds a marker to an isolated
ISO copy to run the firmware KMS checks without Mesa. It boots standard VGA and VirtIO separately.
The guest discovers properties by name, checks fresh GETFB handles, tries a test-only flip,
rejects fractional source coordinates and oversized property counts, commits a flip with an event,
disables and restores the entire output, destroys the user blob and restores the console.

Only advertised timings are accepted on the atomic path. The current mode is reported via a
permanent timing blob, so deleting a user blob cannot invalidate scanout. Validation happens
before programming the driver. On a flush failure the kernel attempts to restore the previous
scanout. A commit that leaves the primary plane and CRTC unchanged (a cursor move) does not touch
the scanout. A cursor commit uploads the image only for a new framebuffer or hotspot, like Linux
virtio-gpu, and otherwise only moves it.

A transaction may touch several outputs. Every output is planned and checked against its current
state before any is programmed, so an invalid output fails the whole commit. A blocking commit
programs the outputs one by one; if the device refuses one, the outputs already changed are set back
to their previous state (best effort). Each CRTC has at most one nonblocking commit in flight; another
commit on the same CRTC returns EBUSY, as in Linux, while other CRTCs stay free. A queued commit pins
its submitter, holds references on the framebuffers it will show, reserves one event per CRTC and
copies the mode. An asynchronous backend error is logged and a completion event still releases the client.

### Framebuffer lifetime
Like Linux `drm_framebuffer`, a framebuffer is reference counted: its owner holds one reference until
RMFB, CLOSEFB or the owner's close, and every plane that shows it (primary, overlay, cursor) and every
queued commit holds one more. The ID stays valid until the last reference goes; then the framebuffer
leaves the ID table and drops its GEM object. RMFB first switches off the planes that show the
framebuffer and turns queued commits that would show it into disables. CLOSEFB only gives up the
owner's reference, so the planes keep showing it. The boot framebuffer is never freed.

Each output has a primary and a software overlay plane, set through SETPLANE or atomic properties.
The overlay uses a private, memory-accounted shadow buffer for guest-backed frames. It copies an
opaque XRGB8888 rectangle without changing either client buffer. A commit that keeps the overlay may
not change the output's size or switch the primary to a host-only buffer (EBUSY); disabling the
overlay in the same commit is fine, because a commit disables the overlay first and sets it last.

For a live connection test run `bash tools/test/graphics/drm_kms.sh --hotplug` with QEMU's D-Bus display,
`dbus-run-session` and `gdbus`. The test uses an isolated bus and asks QEMU to connect an 800×600
second head, displays a framebuffer there, disconnects it and checks the CRTC.
The default test enumerates two virtual connectors without requiring D-Bus.
Both tests also exercise the legacy cursor and the atomic cursor plane on VirtIO (show, move, scaled
image rejected, RMFB switches it off), the atomic overlay, a CLOSEFB framebuffer that lives exactly as
long as its plane, an all-or-nothing commit over two outputs, vblank timestamps, nonblocking flips and
overlay bounds. They do not measure physical display timing.

## Display timing and hotplug
Neither backend has a retrace interrupt, so each output runs a software frame clock: frame `n` starts at
`n × period` on the monotonic clock, with the period from the mode timing (`htotal × vtotal / clock`, Linux
`drm_calc_timestamping_constants`). Sequences wrap at 32 bits and events carry the start time of their frame, as
Linux vblank timestamps do. The clock cannot guarantee tear-free output.

One display worker thread (started on first use) sleeps on a wait queue and does no periodic work. Two things wake it:
- a one-shot `timer_event_t` armed for the earliest frame a pending commit or `WAIT_VBLANK` event waits for (a scan of
  the 32 event slots, a small fixed bound); with nothing pending the timer is cancelled,
- the driver's display-change interrupt (`drm_mode_outputs_changed`). The worker then reprobes the outputs, disables
  CRTCs whose connector went away and sends a card change uevent with `HOTPLUG=1`.

A blocking `WAIT_VBLANK` sleeps once until the target frame starts (at most 3 s, then `EBUSY`, like Linux).
