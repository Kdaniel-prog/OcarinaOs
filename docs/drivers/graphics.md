# Graphics: VirtIO-GPU and the DRM ABI

Status 2026-12-13 (phase H6). QEMU only: `-vga virtio` for 2D/KMS, `-device virtio-vga-gl` for virgl 3D. Unmodified
Ubuntu Mesa renders OpenGL ES through virgl; Venus (Vulkan) is implemented but blocked on the host (see below).

```
Mesa (virgl Gallium driver, venus Vulkan driver)   compositor / KMS clients
        │ DRM_IOCTL_VIRTGPU_*                            │ DRM_IOCTL_MODE_*
        ▼                                                ▼
/dev/dri/renderD128 ─────────── kernel/drm ─────────── /dev/dri/card0
   drm.c         core: nodes, per-process clients, ioctl dispatch, GEM handles, PRIME, events
   drm_mode.c    KMS: one CRTC/encoder/connector on scanout 0, dumb buffers, framebuffers
   drm_virtgpu.c virtio-gpu driver ioctls
        │
hal/display/virtio_gpu.c   PCI transport, control queue, 2D + virgl 3D commands
```

## VirtIO-GPU driver (`hal/display/virtio_gpu.c`)
- **Transport:** modern virtio-pci (vendor capabilities: common, notify, device config, and the shared-memory
  capability with id `VIRTIO_GPU_SHM_ID_HOST_VISIBLE`) with a legacy I/O-port fallback. The legacy queue uses the
  device's queue size and the legacy ring layout. Only the control queue is set up.
- **Host-visible memory:** with `hostmem=` QEMU exposes a BAR window. The driver records its physical range but does
  not map it in the kernel; only userspace maps blobs placed in it (`[VGPU] ... host-visible memory` at boot).
- **Features:** `VIRTIO_F_VERSION_1` (modern only), `VIRTIO_GPU_F_VIRGL`, `F_EDID`, `F_RESOURCE_BLOB` and
  `F_CONTEXT_INIT` when the device offers them.
- **Boot:** queries capsets (virgl only), the display info of scanout 0 and the EDID physical size. Then it creates
  resource 1, backs it with the firmware (GOP) framebuffer and scans it out. The resource is `pitch / 4` pixels wide,
  so host strides match the guest pitch.
- **Commands:** `RESOURCE_CREATE_2D/3D`, `RESOURCE_ATTACH_BACKING` (one contiguous entry), `RESOURCE_UNREF`,
  `SET_SCANOUT`, `TRANSFER_TO_HOST_2D`, `RESOURCE_FLUSH`, `GET_CAPSET_INFO`, `GET_CAPSET`, `GET_EDID`,
  `CTX_CREATE/DESTROY`, `CTX_ATTACH/DETACH_RESOURCE`, `TRANSFER_TO_HOST_3D`, `TRANSFER_FROM_HOST_3D`, `SUBMIT_3D`,
  `RESOURCE_CREATE_BLOB` (one guest memory entry), `RESOURCE_MAP_BLOB`, `RESOURCE_UNMAP_BLOB`.
- **Completion:** the control queue gets MSI-X table entry 0 through `pci_attach_interrupt`. A command sleeps on a
  wait queue until the interrupt reports a used-ring entry (`[VGPU] control queue completes through MSI-X`). One
  command is in flight at a time: the kernel lock is dropped while a command sleeps ([../scheduler.md](../scheduler.md)),
  so the shared command page has its own sleep lock (`command_lock`). Only the legacy transport and devices without
  MSI-X still poll the used ring with a bounded loop; there a timeout disables the device.
- **Fences:** 3D transfers and `SUBMIT_3D` carry `VIRTIO_GPU_FLAG_FENCE` and a rising fence id. The device answers a
  fenced command only after the fence has signalled, so these calls return with the work done. The CPU now sleeps
  instead of spinning, but the guest still never overlaps CPU work with GPU work. Asynchronous fences per ring are
  ticket GFX-3.

The cursor queue is not used. A DRM cursor (`DRM_IOCTL_MODE_CURSOR` or a cursor plane) will bring it back.

## DRM device nodes (`kernel/drm`)
`devfs_init` creates `/dev/dri/card0` (primary) and `/dev/dri/renderD128` (render) when the VirtIO-GPU driver is active.
Both share one vnode op table. Render nodes reject non-render ioctls with `-EACCES`, as Linux does.
The ioctl path copies arguments like Linux `drm_ioctl`: it matches the ioctl by number, copies in/out the size encoded
in the user's request and zero-fills the rest. Older and newer struct sizes (for example the 32/40/64-byte
`drm_virtgpu_execbuffer`) therefore all work. Struct layouts and numbers live in `kernel/drm/drm_uapi.h`.

### Coverage
| ioctl | Status | Notes |
|-------|--------|-------|
| `VERSION` | ✅ | `virtio_gpu` 0.1.0, desc `virtio GPU`, like Linux |
| `GET_CAP` | ✅ | dumb buffers, PRIME import/export, monotonic timestamps, 64×64 cursor size; no async flip, modifiers or syncobj |
| `SET_CLIENT_CAP` | 🟡 | stereo 3D and aspect ratio accepted. `ATOMIC` → `-EOPNOTSUPP`, `UNIVERSAL_PLANES` → `-EINVAL` until planes exist |
| `SET_MASTER`, `DROP_MASTER` | ✅ | always succeed (single seat) |
| `GEM_CLOSE` | ✅ | |
| `PRIME_HANDLE_TO_FD`, `PRIME_FD_TO_HANDLE` | 🟡 | dma-buf fd is a mappable vnode. Exported objects are pinned (see limits) |
| `MODE_GETRESOURCES`, `GETCONNECTOR`, `GETENCODER`, `GETCRTC` | ✅ | CRTC 1, encoder 2, connector 3 (`VIRTUAL`); framebuffer ids start at 16 |
| `MODE_SETCRTC` | ✅ | any mode that fits the framebuffer; `fb_id = -1` keeps the current one; mode-less call disables |
| `MODE_CREATE_DUMB`, `MAP_DUMB`, `DESTROY_DUMB` | ✅ | 32 bpp only (like virtio-gpu), 2D resource `B8G8R8X8` |
| `MODE_ADDFB`, `ADDFB2`, `RMFB` | ✅ | `XRGB8888`, `ARGB8888`, offset 0, no modifiers |
| `MODE_PAGE_FLIP` | ✅ | completes immediately; `DRM_MODE_PAGE_FLIP_EVENT` queues a `drm_event_vblank` read from the fd |
| `MODE_DIRTYFB` | ✅ | transfers the damaged clips to the host and flushes them (needed for front-buffer rendering) |
| `VIRTGPU_GETPARAM` | ✅ | `3D_FEATURES`, `CAPSET_QUERY_FIX`, `RESOURCE_BLOB`, `HOST_VISIBLE`, `CONTEXT_INIT`, `SUPPORTED_CAPSET_IDs`; `CROSS_DEVICE` reports 0 |
| `VIRTGPU_GET_CAPS` | ✅ | fetched from the host on every call |
| `VIRTGPU_RESOURCE_CREATE`, `RESOURCE_INFO`, `MAP` | ✅ | 3D resource with virgl, otherwise 2D with Linux's 2D restrictions |
| `VIRTGPU_EXECBUFFER` | 🟡 | `FENCE_FD_OUT` returns an always-signalled fence fd (`SYNC_IOC_MERGE` of two gives another one); `FENCE_FD_IN` accepts only those; `RING_IDX` checked against `NUM_RINGS`; each submission is copied to its own contiguous pages (up to 1 MiB); no syncobjs |
| `VIRTGPU_WAIT` | ✅ | never busy, because submission is synchronous |
| `VIRTGPU_TRANSFER_TO_HOST`, `TRANSFER_FROM_HOST` | ✅ | fenced 3D transfers; 2D transfer without virgl, like Linux |
| `VIRTGPU_CONTEXT_INIT` | 🟡 | capset id, ring count accepted; ring polling and debug name ignored. Venus contexts (capset 4) run in step 13 |
| `VIRTGPU_RESOURCE_CREATE_BLOB` | 🟡 | `BLOB_MEM_GUEST`, `HOST3D`, `HOST3D_GUEST`; flags `USE_MAPPABLE`, `USE_SHAREABLE` (`USE_CROSS_DEVICE` → `-EINVAL`); the optional command stream is submitted first, as in Linux. Venus (`HOST3D`) runs in step 13 |
| `MODE_GETPLANERESOURCES`, `GETPLANE`, `SETPLANE`, `ATOMIC`, `GETPROPERTY`, `OBJ_GETPROPERTIES`, `GETFB`, `CURSOR`, `WAIT_VBLANK`, syncobj ioctls | ❌ | next steps for a real compositor |

### Objects and clients
- **GEM objects** are physically contiguous, zeroed guest pages plus one host resource. Host blobs (`BLOB_MEM_HOST3D`)
  have no guest pages; a mappable one gets a range in the host-visible region (first fit over the live blobs) and
  `RESOURCE_MAP_BLOB` places it there. `MAP_DUMB` / `VIRTGPU_MAP` return a fake offset `(slot + 1) << 32`.
- **Mappings:** `mmap` on the DRM fd goes through the vnode operation `mmap_redirect`, which swaps in the object's own
  dma-buf vnode and makes the offset relative to it. The memory region then retains that vnode, and its `open`/`close`
  hold a GEM reference, so like Linux's `drm_gem_vm_open` a mapping keeps the object (and its host-visible range)
  alive until `munmap`. Guest pages also carry page references ([../linux-abi.md](../linux-abi.md)).
- **Clients:** Linux keeps DRM state per open file. Our vnodes have no per-open data yet, so state is kept **per
  process**: GEM handles, the virgl context (id = client slot + 1), queued events and owned framebuffers. A process
  that opens the device twice shares one client. A client is released when its last DRM fd is closed. Its framebuffers
  are removed, its handles closed, its context destroyed, and the boot framebuffer is scanned out again if the CRTC was
  left disabled (like Linux fbdev restore on last close).
- **virgl contexts** are created lazily, as in Linux: on the first handle, transfer or submission, or by `CONTEXT_INIT`.
  Every new handle is attached to the client's context with `CTX_ATTACH_RESOURCE`.

## Device discovery (libdrm, Mesa)
libdrm finds the GPU without udev: `drmGetNodeTypeFromFd` checks `st_rdev`, and `drmGetDevices2` walks `/sys`.
- `card0` and `renderD128` report `st_rdev` 226:0 and 226:128 (`vnode_t.represented_device`, Linux's
  `new_encode_dev` packing; `stat` and `statx` fill it).
- `drm_create_device_nodes` adds the Linux layout through `kernel/vfs/sysfs.c` ([../filesystems.md](../filesystems.md#sysfs)):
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
`make test` step 5 ([../testing.md](../testing.md)) runs `userspace/drm_test` (started at boot from the `drm_test`
Limine module, found by name so the fixed module indices stay untouched):
- On `-vga virtio`: `VERSION`, `GETRESOURCES`, `GETCONNECTOR`, `GETENCODER`, `GETCRTC`, two dumb buffers mapped and
  drawn, `ADDFB`, `SETCRTC`, `DIRTYFB`, `PAGE_FLIP` with an event read back through `poll` + `read`, restore of the
  original CRTC, `RMFB`, `DESTROY_DUMB`.
- On `-device virtio-vga-gl -display sdl,gl=on` with `SDL_VIDEODRIVER=offscreen` (headless; works in WSL2 through
  WSLg's GL): `GETPARAM`, `GET_CAPS` (virgl2), `RESOURCE_CREATE` (3D), `EXECBUFFER` with a virgl NOP and an out-fence,
  `TRANSFER_TO_HOST` (3D), `WAIT`, `GEM_CLOSE`. The kernel logs `[VGPU] virgl 3D enabled` and `[DRM] 3D context 1 created`.
  `-display egl-headless` does not work in WSL2 (no DRM render node on the host).
`make run-uefi-3d` opens a window with virgl enabled.

Step 13 boots `virtio-vga-gl,hostmem=256M` with a Mesa disk (`tools/test/make_mesa_disk.sh`): MSI-X completion,
the host-visible region, Mesa's virgl driver chosen through `/sys` discovery, and the GLES triangle
(`tools/test/mesa_gles_test.c`). With a Venus-capable QEMU it boots `blob=true,hostmem=1G,venus=true` instead and
also requires `tools/test/mesa_vulkan_test.c` to find `Virtio-GPU Venus` and read back its triangle.

Untested: the legacy transport, `CONTEXT_INIT`, `RING_IDX`, blob resources, PRIME export/import,
`TRANSFER_FROM_HOST`, EDID sizes.

## Limits
- DRM state is per process, not per open file (GFX-1).
- `read` on the DRM fd never blocks; call `poll` first, as libdrm users do.
- No per-command timeout or device reset once commands sleep on the interrupt (GFX-3).
- One scanout, no hardware cursor, no gamma, no vblank counter beyond page-flip events.
- Buffer objects and command streams need physically contiguous memory.
- `/sys` holds only the GPU's entries; the rest of COMPAT-2 (other devices, uevents) is open.
