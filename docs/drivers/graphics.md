# Graphics: VirtIO-GPU and the DRM ABI

Status 2026-12-12 (phase H6). QEMU only: `-vga virtio` for 2D/KMS, `-device virtio-vga-gl` for virgl 3D.

```
Mesa (virgl Gallium driver, later venus Vulkan)   compositor / KMS clients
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
- **Transport:** modern virtio-pci (vendor capabilities: common, notify, device config) with a legacy I/O-port
  fallback. The legacy queue uses the device's queue size and the legacy ring layout. Only the control queue is set up.
- **Features:** `VIRTIO_F_VERSION_1` (modern only), `VIRTIO_GPU_F_VIRGL`, `F_EDID`, `F_RESOURCE_BLOB` and
  `F_CONTEXT_INIT` when the device offers them. Blob resources are negotiated but not used yet.
- **Boot:** queries capsets (virgl only), the display info of scanout 0 and the EDID physical size. Then it creates
  resource 1, backs it with the firmware (GOP) framebuffer and scans it out. The resource is `pitch / 4` pixels wide,
  so host strides match the guest pitch.
- **Commands:** `RESOURCE_CREATE_2D/3D`, `RESOURCE_ATTACH_BACKING` (one contiguous entry), `RESOURCE_UNREF`,
  `SET_SCANOUT`, `TRANSFER_TO_HOST_2D`, `RESOURCE_FLUSH`, `GET_CAPSET_INFO`, `GET_CAPSET`, `GET_EDID`,
  `CTX_CREATE/DESTROY`, `CTX_ATTACH/DETACH_RESOURCE`, `TRANSFER_TO_HOST_3D`, `TRANSFER_FROM_HOST_3D`, `SUBMIT_3D`.
- **Completion:** one command is in flight at a time. The driver polls the used ring with a bounded loop
  (device interrupts are masked with `VIRTQ_AVAIL_F_NO_INTERRUPT`). Syscalls are not preempted, so no lock is needed.
  A timeout disables the device. Phase H1 (MSI-X + wait queues) replaces the polling with a sleep on the queue interrupt.
- **Fences:** 3D transfers and `SUBMIT_3D` carry `VIRTIO_GPU_FLAG_FENCE` and a rising fence id. The device answers a
  fenced command only after the fence has signalled, so these calls return with the work done. This is correct but
  serial: the guest never overlaps CPU work with GPU work. Asynchronous fences need the queue interrupt (H1).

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
| `VIRTGPU_GETPARAM` | ✅ | `3D_FEATURES`, `CAPSET_QUERY_FIX`, `CONTEXT_INIT`, `SUPPORTED_CAPSET_IDs`; blob and host-visible report 0 |
| `VIRTGPU_GET_CAPS` | ✅ | fetched from the host on every call |
| `VIRTGPU_RESOURCE_CREATE`, `RESOURCE_INFO`, `MAP` | ✅ | 3D resource with virgl, otherwise 2D with Linux's 2D restrictions |
| `VIRTGPU_EXECBUFFER` | 🟡 | `FENCE_FD_OUT` returns an always-signalled fence fd; `FENCE_FD_IN` accepts only those; `RING_IDX` checked against `NUM_RINGS`; no syncobjs |
| `VIRTGPU_WAIT` | ✅ | never busy, because submission is synchronous |
| `VIRTGPU_TRANSFER_TO_HOST`, `TRANSFER_FROM_HOST` | ✅ | fenced 3D transfers; 2D transfer without virgl, like Linux |
| `VIRTGPU_CONTEXT_INIT` | 🟡 | capset id, ring count accepted; ring polling and debug name ignored. Untested: QEMU 8.2's `virtio-vga-gl` does not offer `F_CONTEXT_INIT` |
| `VIRTGPU_RESOURCE_CREATE_BLOB` | ❌ | needed by venus |
| `MODE_GETPLANERESOURCES`, `GETPLANE`, `SETPLANE`, `ATOMIC`, `GETPROPERTY`, `OBJ_GETPROPERTIES`, `GETFB`, `CURSOR`, `WAIT_VBLANK`, syncobj ioctls | ❌ | next steps for a real compositor |

### Objects and clients
- **GEM objects** are physically contiguous, zeroed guest pages plus one host resource. `MAP_DUMB` / `VIRTGPU_MAP`
  return a fake offset `(slot + 1) << 32`, and `mmap` on the DRM fd maps the pages behind it.
- **Clients:** Linux keeps DRM state per open file. Our vnodes have no per-open data yet, so state is kept **per
  process**: GEM handles, the virgl context (id = client slot + 1), queued events and owned framebuffers. A process
  that opens the device twice shares one client. A client is released when its last DRM fd is closed. Its framebuffers
  are removed, its handles closed, its context destroyed, and the boot framebuffer is scanned out again if the CRTC was
  left disabled (like Linux fbdev restore on last close).
- **virgl contexts** are created lazily, as in Linux: on the first handle, transfer or submission, or by `CONTEXT_INIT`.
  Every new handle is attached to the client's context with `CTX_ATTACH_RESOURCE`.

## How Mesa will use it
- **virgl (OpenGL):** Mesa's `virtio_gpu` Gallium driver opens `renderD128`, reads `VIRTGPU_GETPARAM` and `GET_CAPS`
  (capset 2, virgl2), creates resources with `RESOURCE_CREATE` and sends Gallium command streams with `EXECBUFFER`.
  It synchronises with `WAIT` and fence fds. All of those exist now.
- **venus (Vulkan):** needs `CONTEXT_INIT` with capset 4, `RESOURCE_CREATE_BLOB`, and host-visible memory (the
  `VIRTIO_GPU_SHM_ID_HOST_VISIBLE` shared-memory region and `RESOURCE_MAP_BLOB`). On the host it needs QEMU with
  venus enabled. This is the path to DXVK/VKD3D games.
- **Before Mesa can load**, the Linux ABI still needs (phase H5): `fstat` reporting a character device with major 226
  (`st_rdev`), `/sys/dev/char/226:*` and `/sys/class/drm` for libdrm's device enumeration, real `sync_file` fds, and
  vnode reference counts.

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

Untested: the legacy transport, `CONTEXT_INIT`, `RING_IDX`, PRIME export/import, `TRANSFER_FROM_HOST`, EDID sizes,
and every real Mesa workload.

## Limits
- Exported (PRIME) objects are pinned, and the pages of a mapped object are not returned to the PMM when the object
  is destroyed. `fork`/`dup` do not reference-count vnodes and `munmap` does not tell the driver, so freeing them could
  leave a live mapping on freed memory. Fixed with vnode reference counts and VM-area tracking (H5).
- Process exit does not close fds, so a client of a process that exits without `close` is never released.
- `read` on the DRM fd never blocks; call `poll` first, as libdrm users do.
- One scanout, no hardware cursor, no gamma, no vblank counter beyond page-flip events.
- Buffer objects need physically contiguous memory, and the command-stream staging buffer grows to the largest
  submission (1 MiB cap).
