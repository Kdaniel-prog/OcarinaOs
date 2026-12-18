# Cameras: USB Video Class and V4L2 `/dev/video*` (ticket H06)

USB webcams work like on Linux: the `uvcvideo` class driver binds Video Control interfaces through the usb bus, and
each camera becomes a V4L2 capture node `/dev/videoN` (major 81) with `/sys/class/video4linux/videoN` below the USB
interface. Applications use the Linux V4L2 ioctl ABI unchanged (`libv4l2`, GStreamer `v4l2src`, Chromium, OBS).

| Path | What |
|------|------|
| `kernel/drivers/camera/uvc/uvc.c` | probe, class requests, processing-unit controls, unplug (Linux `uvc_driver.c`, `uvc_ctrl.c`) |
| `kernel/drivers/camera/uvc/uvc_descriptors.c` | Video Control and Video Streaming class descriptors (untrusted input) |
| `kernel/drivers/camera/uvc/uvc_format.c` | formats, frame sizes and rates; probe and commit negotiation (Linux `uvc_v4l2.c`) |
| `kernel/drivers/camera/uvc/uvc_stream.c` | isochronous and bulk transfers, payload decoding (Linux `uvc_video.c`) |
| `kernel/drivers/camera/video4linux/video_device.c` | `/dev/videoN` nodes: ioctl dispatch, controls, queue owner, unplug (Linux `v4l2-dev.c`, `v4l2-ioctl.c`) |
| `kernel/drivers/camera/video4linux/video_queue.c` | MMAP buffers, QBUF/DQBUF, poll, dma-buf export (Linux videobuf2) |
| `kernel/drivers/camera/video4linux/v4l2_uapi.h` | the `videodev2.h` structures and ioctl numbers (x86_64 layout, size-checked) |

## UVC driver
- **Descriptors** (`uvc_descriptors.c`): the walk uses the shared bounds-checked `usb_descriptor_next`. The VC header
  names the streaming interface and the UVC version (1.0, 1.1 or 1.5: probe control of 26, 34 or 48 bytes); the
  processing unit gives its `bmControls`. The VS input header names the video endpoint; uncompressed formats are known
  by their GUID (YUY2, UYVY, NV12) and MJPEG by its subtype; each frame descriptor gives the size, the maximum frame
  size (computed from the depth for uncompressed frames, like Linux) and discrete or stepwise intervals. Frames without
  a size, truncated frames and formats left without frames are skipped with a `[UVC] ... skipped` log line. A bulk
  endpoint in alternate setting 0 makes a bulk camera; otherwise every alternate setting with the isochronous video
  endpoint is a bandwidth choice.
- **Formats** (`uvc_format.c`): `ENUM_FMT`, `ENUM_FRAMESIZES` and `ENUM_FRAMEINTERVALS` read the description.
  `TRY_FMT` and `S_FMT` pick the format (the first one when unknown) and the nearest size by area difference, then probe
  the device (`SET_CUR` + `GET_CUR` on `VS_PROBE_CONTROL`), which answers with the frame and payload sizes; `S_PARM`
  rounds the frame interval to the nearest supported one and probes again. Intervals convert to fractions like Linux
  `uvc_simplify_fraction`. At probe the device's default (`GET_DEF`) selects the first format.
- **Streaming** (`uvc_stream.c`): `STREAMON` commits the probe (`VS_COMMIT_CONTROL`), then
  - isochronous: picks the alternate setting with the least bandwidth that still carries one payload
    (`dwMaxPayloadTransferSize`) per service interval and opens a `usb_stream_t` of 128 packets that interrupts every 32
    (16 ms of high-speed microframes, 250 interrupts per second); each packet is one payload. A ring overrun restarts
    the ring from the callback;
  - bulk: configures the endpoint and keeps one 16 KiB transfer in flight (a TRB never crosses 64 KiB, so it is shorter
    when the DMA buffer straddles a boundary). A payload spans transfers until a short one or
    `dwMaxPayloadTransferSize` (Linux `uvc_video_decode_bulk`). A transfer error fails the queue (`DQBUF` returns `EIO`),
    since clearing a halt sleeps.
- **Payloads** (UVC 1.5 section 2.4.3.3): a header shorter than 2 bytes or longer than the payload drops it. A toggled
  frame identifier begins a frame (the frame is counted in the sequence even when no buffer is queued, and dropped
  then) and ends the last one even without its end bit; the end bit completes the buffer; the error bit marks it.
  Uncompressed frames must fill their buffer exactly, or they are flagged `V4L2_BUF_FLAG_ERROR` (Linux
  `uvc_video_validate_buffer`), which also catches the frame the stream joined in its middle.
- **Controls**: the processing unit's announced controls that answer `GET_INFO`, `GET_MIN`, `GET_MAX`, `GET_RES` and
  `GET_DEF`, mapped like Linux `uvc_ctrl_mappings`: brightness, contrast, saturation, hue, automatic white balance,
  gamma, gain, automatic hue, white balance temperature, sharpness and backlight compensation (booleans for the
  automatic ones). They are sorted by V4L2 id so lookups are binary searches. `GET_CUR` and `SET_CUR` run on every
  `G_CTRL`, `S_CTRL`, `G_EXT_CTRLS` and `S_EXT_CTRLS`.
- **Names**: the card is the product string, else `UVC Camera (vvvv:pppp)`; `bus_info` is `usb-<bus path>`.

Missing: camera-terminal controls (exposure, focus, zoom, pan and tilt), extension units and their quirk tables,
menu controls (power-line frequency), H.264 and other frame-based formats, still images, metadata nodes, more than one
streaming interface per camera, clock recovery from the payload timestamps (frames carry the host's monotonic
time at their first payload), and `USERPTR` and `DMABUF` import.

## V4L2 ABI (`video4linux/`)
Ioctls: `QUERYCAP`, `ENUM_FMT`, `G/S/TRY_FMT`, `ENUM_FRAMESIZES`, `ENUM_FRAMEINTERVALS`, `G/S_PARM`, `ENUMINPUT`,
`G/S_INPUT`, `QUERYCTRL`, `QUERY_EXT_CTRL`, `G/S_CTRL`, `G/S/TRY_EXT_CTRLS`, `REQBUFS`, `QUERYBUF`, `QBUF`, `DQBUF`,
`EXPBUF`, `STREAMON`, `STREAMOFF`. Arguments are copied in and out by their `_IOC` size like Linux `video_usercopy`.

- **Buffers** (videobuf2 semantics): `REQBUFS` allocates up to 32 MMAP buffers of `sizeimage` (zeroed pages, page
  runs, not contiguous); each is a vnode whose `page` operation backs `mmap` at the offset `QUERYBUF` reports.
  `EXPBUF` opens a dma-buf fd on the same vnode. Mappings and exported fds hold references, so `REQBUFS 0` or the
  owner's close orphan the memory instead of freeing it under them. Timestamps are monotonic, taken at the frame's
  start (`V4L2_BUF_FLAG_TSTAMP_SRC_SOE`).
- **Queue owner**: the file that allocated the buffers owns the queue (Linux `vb2_queue_is_busy`); another open file
  gets `EBUSY` from `REQBUFS`, `QBUF`, `DQBUF`, `EXPBUF`, `STREAMON`, `STREAMOFF`, `S_FMT` and `S_PARM`, and may query.
  The owner's close stops the stream and frees the buffers.
- **Waiting**: `DQBUF` sleeps on the queue's wait queue without the device lock, unless the file is non-blocking
  (`EAGAIN`); `poll`, `select` and `epoll` report `POLLIN` for a done buffer and `POLLERR` while stopped.

## Locking
- `video_device_t.lock` (sleeping): ioctls, the owner's close, unplug and every driver operation (class
  requests use the camera's one DMA page under it). `DQBUF` drops it while it sleeps. `mmap` does not take it: the
  mmap caller holds the address-space lock, and an ioctl holding the video lock may fault on user memory.
- `video_queue_t.lock` (spinlock, interrupts off): the queued and done lists, buffer states, `streaming`, `error`,
  the frame sequence, and the buffer table, which `REQBUFS` publishes and unpublishes under it so `mmap` looks a
  buffer up and takes its reference under it alone (vnodes are released after it is dropped). Transfer callbacks take it; it is never held while sleeping, copying user memory or taking
  another lock (the wake-up comes after it is released).
- The xHCI lock: transfer callbacks run under it and they alone touch the stream state (`running`, the frame being
  filled, the bulk payload). `uvc_stream_stop` clears `running` under it before it stops the transfers, so no callback
  resubmits or restarts the ring afterwards.
- Order: video lock, then the xHCI lock, then the queue lock, then a wait queue's lock. The `/dev/video*` file
  operations are `lock_free`: `poll` and `close` run without the kernel lock; `disconnected` and `references` are atomics.
  Sleepers use `linux_wait_queue_sleep_unless`, which rechecks the queue under its lock, so a wake-up from a callback
  between the check and the sleep is not lost. `make test` step 31 streams while three threads set controls, call
  `QUERYBUF`, map buffers and poll the same file (`RACE` on both cameras).

## Unplug
The USB core disables the slot first: isochronous packets complete as cancelled, a pending bulk transfer gets the
device-gone code, and no DMA reaches the buffers afterwards (a slot that never confirmed its stop keeps its DMA memory
forever). Then `uvc_disconnect` calls `video_device_disconnect`: under the video lock it marks the device
disconnected, stops the stream and fails the queue, so a sleeping `DQBUF` returns `EIO` and `poll` reports `POLLERR`
(later calls get `ENODEV`); then it frees the minor, unlinks `/dev/videoN`, removes the class device and drops the
driver's reference. Open files, mappings and dma-buf fds keep the video device and their buffers until they go; the
last reference frees the camera (`[V4L2] videoN freed`).

## Resource budget
Idle cameras cost no CPU: there is no polling, only transfer completions while streaming. The isochronous ring
(128 packet slots) and the bulk buffer exist only between `STREAMON` and `STREAMOFF`; buffers only between `REQBUFS`
and `REQBUFS 0` or the owner's close. Each camera keeps its descriptor summary and one DMA page for class requests.

## Proof (`make test` step 31)
QEMU has no webcam, so `tools/test/hardware/usb/usb_redirect_device.py` plays one: it speaks the usbredir protocol
as the USB host side of `-device usb-redir` and presents a high-speed UVC 1.1 camera with YUYV and MJPEG at 160x120
and 320x240, 30 and 15 frames per second, four processing-unit controls, and either isochronous alternate settings
of 512, 1024 and 3x1024 bytes (`uvc-camera-isochronous`), a bulk endpoint whose 16 KiB payloads span transfers
(`uvc-camera-bulk`), or a malformed second frame descriptor (`uvc-camera-invalid`). YUYV frame n holds
`(x + y + n) mod 256` at byte x of row y, so the guest can check every byte.

`tools/test/hardware/usb/webcam.sh` boots the test ISO with the three cameras; `tools/test/hardware/usb/v4l2_test.c`
(static glibc, the autostart program) checks each camera's capabilities, formats, negotiation and controls, streams
each format through `mmap`, `poll` and `epoll`, compares an `EXPBUF` mapping, checks the queue owner, then streams from
two cameras while the host unplugs them. The device side reports the commits, control writes and frames sent. It needs
a QEMU with usb-redir (the distribution's `qemu-system-x86`), else the step is a SKIP. Run it alone with
`bash tools/test/hardware/usb/webcam.sh ~/webcam qemu64` after `make iso-test`; the work directory must be on a Linux
filesystem (QEMU's unix sockets do not work on `/mnt/b`).

The same program runs on Linux: `v4l2_test /dev/video0` checks a real camera (capabilities, controls listed, the first
frame of the current format), and with the usb-redir cameras attached to a Linux guest it runs the full test. Checks on
real cameras are listed as PHYSICAL HARDWARE REQUIRED in [../hardware-test-checklist.md](../hardware-test-checklist.md).
