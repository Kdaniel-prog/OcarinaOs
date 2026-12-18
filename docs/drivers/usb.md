# USB and Bluetooth (phase H2)

USB is how keyboards and mice reach modern PCs, many of which have no PS/2 port.
The stack is an xHCI host controller driver, a small USB core, and class drivers for HID, hubs, mass storage,
Bluetooth, audio ([audio.md](audio.md)) and video ([camera.md](camera.md)).

| File | Role |
|------|------|
| `kernel/drivers/usb/host/xhci.c/h` | xHCI host controller: rings, slots, root ports, transfers |
| `kernel/drivers/usb/usb.c/h` | USB core: enumeration, configuration, class driver dispatch, hotplug, the USB thread |
| `kernel/drivers/usb/usb_descriptors.c` | descriptor walking for the core and class drivers: alternate settings, endpoints, SuperSpeed companions (untrusted input, fuzzed) |
| `kernel/drivers/usb/stream/usb_stream.c/h` | isochronous streams (below); used by USB audio and UVC cameras |
| `kernel/drivers/usb/hid/usb_hid.c/h` | HID: boot protocol keyboards and mice, report protocol devices (gamepads, tablets) |
| `kernel/drivers/usb/hid/hid_report.c/h` | HID report descriptor parser and evdev mapping ([input.md](input.md)) |
| `kernel/drivers/usb/usb_hub.c/h` | USB 2 and USB 3 hubs |
| `kernel/drivers/usb/storage/usb_storage.c/h` | Mass storage: Bulk-Only Transport + SCSI, read and write, on `kernel/block` |
| `kernel/drivers/bluetooth/bluetooth.c/h` | Bluetooth HCI over USB behind the `bt_*` API |

## Interrupts and the USB thread
`usb_initialize()` starts the USB thread, which finds every xHCI controller (PCI class 0C/03/30), starts it and then
loops: process the event rings, attach or detach devices on root port changes, run each class driver's `poll` hook
(hub port changes, restarting endpoints after errors), then sleep in `xhci_wait_for_work()`.

The controller interrupts through `pci_attach_interrupt` (MSI-X, MSI or INTx) with `IMAN.IE` and `USBCMD.INTE` set
and an interrupt moderation of 1 ms (`IMOD`, at most 1000 interrupts per second). The handler only acknowledges
`IMAN.IP` and `USBSTS.EINT` and wakes `event_wait_queue`. Whoever waits next processes the event ring: the USB
thread, or a thread in `xhci_wait_for_flag()` (enumeration, synchronous transfers, commands), which sleeps on the
same queue with its timeout as the deadline. Transfer callbacks run from event processing and never wait. A
controller without any interrupt sets `polling_needed`, and then every waiter wakes once per tick instead.

An idle bus causes no wakeups: a HID device that sends nothing completes no transfer, so the controller stays quiet.

## Locking
The xHCI driver does not rely on the kernel lock (KLOCK-1, [../kernel/scheduler.md](../kernel/scheduler.md)). One
**xHCI lock** (`xhci_lock_acquire`, a recursive sleeping lock) guards every controller, slot, ring and endpoint: each
public `xhci_*` call takes it, and event processing runs under it, so transfer and isochronous callbacks run under it
too and may call `xhci_transfer_submit` and `usb_stream_start` (recursion). Every sleep inside the driver (command and
transfer waits, port reset delays, `xhci_sleep_ticks`, the USB thread's idle wait) drops it at its depth and takes it
back, like the kernel lock across `schedule()`, so state must be read again after a sleep (as the code already does
for slots an unplug may free). The interrupt handler takes no lock; it only acknowledges and wakes `event_wait_queue`.

Endpoint 0 of each device takes one request at a time under the device's `control_lock` (a sleeping lock taken
before the xHCI lock); `usb_control_transfer` uses the shared control buffer under it, and
`usb_control_transfer_buffer` the caller's own DMA buffer, so class drivers may send class requests from several
threads (an ALSA ioctl and the USB thread). Lock order: a class driver's own lock (ALSA card lock, V4L2 device lock),
then the device's control lock, then the xHCI lock. Callbacks never take a class driver's sleeping lock. A class driver
that keeps an asynchronous transfer in flight ends it with `xhci_transfer_cancel` (UVC bulk cameras); its callback may
still run once with a stop code meanwhile, and `XHCI_TRANSFER_STUCK` means the buffer must never be reused.

The device tree (`devices[]`, hubs, ports, class driver binding and `disconnect`) belongs to the USB thread alone:
enumeration, hub status changes, unplug and the class drivers' `poll` hooks all run there, so it needs no lock of its
own. The one exception is resume from S3: the controller's power callback parks the USB thread first (`thread_pause`)
and re-enumerates in the sleep thread while it stays parked ("System sleep"). `xhci_controller_suspend` and
`xhci_controller_resume` take the xHCI lock like every other xHCI call; a reinitialized controller frees each slot
with `DEVICE_GONE` to its endpoints, so an open isochronous stream ends as on unplug and issues no more commands. Fields a callback shares with the thread are read under the xHCI lock (HID's restart state in `hid_poll`). Files
on a USB device hold their class driver's references (ALSA card, V4L2 device), so an unplug that races an open file
only marks it disconnected; the memory goes with the last reference. The evdev event ring has its own irqsave
spinlock, because HID callbacks and ACPI events fill it from any thread while a reader drains it.

## xHCI driver

Bring-up per controller: map BAR0 with `vmm_map_mmio`, take ownership from the firmware (USB Legacy Support
capability, SMIs off), stop and reset (`HCRST`, wait for `CNR` to clear), program `MaxSlotsEn`, the device context
base array (with scratchpad buffers when the controller asks for them), the command ring and one event ring
segment, then set `Run/Stop` and power the ports.

- **Rings:** one page each (255 TRBs + a Link TRB that toggles the cycle bit). The command ring, the event ring and
  every endpoint ring work this way.
- **Slots:** Enable Slot, then Address Device with an input context (slot context + endpoint 0). Contexts are 32 or
  64 bytes (`HCCPARAMS1.CSZ`). Up to 32 slots per controller and 4 controllers.
- **Endpoints:** Configure Endpoint per endpoint. The xHCI interval is computed from `bInterval` (frames for
  low/full speed, exponent for high/super speed).
- **Transfers:** control transfers use Setup/Data/Status TRBs; bulk and interrupt transfers use one Normal TRB.
  Each endpoint has at most one transfer in flight with a completion callback. Synchronous helpers sit on top of
  the same callback.
- **Errors:** a stall or transaction error halts the endpoint. Synchronous callers recover it at once (Reset
  Endpoint + Set TR Dequeue Pointer). Asynchronous users (HID, hubs, Bluetooth) flag it in the callback and call
  `xhci_endpoint_recover()` from their `poll` hook, giving up after 3 attempts.
- **Timeouts:** command completions are matched to their command TRB, so a late completion is not taken for the
  next command. A command that times out is aborted (`CRCR.CA`, then wait until the ring stops). A synchronous
  transfer that times out stops its endpoint (Stop Endpoint, then Set TR Dequeue Pointer past the TRB) before the
  caller gets its buffer back. If the endpoint cannot be stopped the caller gets `XHCI_TRANSFER_STUCK` and keeps
  the buffer away from reuse. Freeing a slot completes its pending transfers with "device gone".
- **Descriptors:** `bMaxPacketSize0` must be 512 on SuperSpeed and a power of two from 8 to 64 otherwise.
- **Root ports:** USB 3 ports enable themselves after link training. USB 2 ports get a port reset. The speed comes
  from `PORTSC`.

DMA memory comes from `pmm_alloc_contiguous`. The driver assumes the controller can address 64 bits (`AC64`),
which is true for QEMU and practically every real xHCI controller.

## Enumeration (USB core)

`usb_device_attach()`: compute the route string and transaction translator (low/full-speed devices behind a
high-speed hub), Enable Slot and Address Device, read the first 8 bytes of the device descriptor to learn the
endpoint 0 packet size (Evaluate Context when it differs), read the device descriptor and the full configuration
descriptor, parse interfaces (alternate setting 0) and endpoints, Set Configuration, then add the device and its
interfaces to the `usb` bus of the driver model (`usb_bus.c`, [driver-model.md](driver-model.md)), which offers each
interface to the class drivers by interface class. A driver's `probe` returns its state or NULL.

`usb_device_detach()` removes children first, then disables the slot (so no callback can fire any more), then
calls each driver's `disconnect`.

## HID: keyboards and mice

Boot keyboards and mice (interface subclass 1, protocol 1 or 2) keep the boot protocol: `SET_PROTOCOL(boot)`,
`SET_IDLE(0)`, then the interrupt IN endpoint is polled by the controller.

- **Keyboard:** each 8-byte report lists the keys held. The driver turns differences into scancode set 1
  bytes (0xE0 prefix for extended keys) and feeds `keyboard_process_scancode()` in `kernel/drivers/input/ps2/kbd.c`, the same path
  as PS/2. The recovery console and `/dev/input/event0` therefore see USB keys with no extra code; extended keys reach
  evdev as their Linux key codes (`KEY_UP`, `KEY_DELETE`, ...).
- **Mouse:** buttons and relative X/Y go to `mouse_process_motion()` in `kernel/drivers/input/ps2/mouse.c`, the same path as PS/2
  (cursor, callbacks, `/dev/input/event1`).
- The PS/2 IRQ handlers share these paths, so USB input runs with interrupts disabled for the call.

Missing for boot devices: key autorepeat (`EV_REP`), keyboard LEDs (Caps Lock via `SET_REPORT`) and the wheel. The
evdev key codes are the set 1 codes the PS/2 driver already pushes; extended keys share codes with their keypad twins,
the same limitation PS/2 has today. Replacing this path with real evdev nodes is ticket INP-1.

## HID: report protocol devices (gamepads, joysticks, tablets)
Every other HID interface (gamepads, joysticks, wheels, absolute pointers such as QEMU `usb-tablet`, pens) goes
through its report descriptor. Probe reads the HID class descriptor's report-descriptor length (stored in
`usb_interface_t.hid_report_descriptor_length` during configuration parsing), fetches the descriptor with
`GET_DESCRIPTOR(0x22)`, parses it with `hid_report_parse()` and creates its own evdev node named
`USB HID vvvv:pppp` with the mapped keys and EV_ABS axes (range, fuzz, flat). Each interrupt IN report goes through
`hid_report_decode()` and `evdev_emit()`. Disconnect unregisters the node. Details and the mapping table:
[input.md](input.md). Vendor drivers such as xpad (Xbox controllers, not HID class) are ticket INP-2.

## Hubs

Class 9: read the hub descriptor (USB 2 type 0x29, USB 3 type 0x2A), tell the controller the slot is a hub (port
count, multi-TT, TT think time), send `SET_HUB_DEPTH` for USB 3 hubs, power every port, and keep the status-change
interrupt endpoint running. Port changes are handled in `poll`: `GET_STATUS`, clear the change bits, reset newly
connected ports, then `usb_device_attach()` with the hub as parent. Up to 8 hubs, 5 tiers deep.

## Mass storage

Interface class 8, subclass 6 (SCSI), protocol 0x50 (Bulk-Only Transport). Probe runs TEST UNIT READY (with
retries), READ CAPACITY(10) and a standard INQUIRY (vendor and product become the disk's model, RMB its `removable` flag;
a device that refuses INQUIRY still registers), then registers a block device `sdX` with the block layer (`kernel/block`, see
[storage.md](storage.md)). A last sector of 0xffffffff triggers READ CAPACITY(16). A failed extended
query or a capacity that overflows the byte count prevents registration. The block layer reads sector 0
and only runs its write test on explicitly marked test disks. Late registration creates a block node,
but does not by itself mount the filesystem.

Transfers ending above LBA 0xffffffff use READ(16) or WRITE(16), including requests crossing that
boundary. Smaller addresses use READ(10) or WRITE(10). The transfer limit is 0xFFFF sectors per
command (the block layer splits larger requests). Requests are serialized by the block layer. `block_flush` sends
SYNCHRONIZE CACHE(10); a device without a write cache may reject it, and that counts as success (no REQUEST SENSE yet).
A command whose status wrapper reports a residue (less data moved than asked) fails, and a stuck transfer is
returned to the block layer as `BLOCK_TRANSFER_DEVICE_STUCK`.

**Reset recovery (Bulk-Only 5.3.4):** when the device loses Bulk-Only sync (the command block is stalled or not
taken, the status wrapper does not arrive, has a bad signature or tag, or reports a phase error), the driver sends the
class request Bulk-Only Mass Storage Reset (`0xFF` to the interface), clears the halt on both bulk endpoints and
retries the command once (`[USB] mass storage: Bulk-Only reset recovery done, retrying the command`). A failed
command (status 1, for example TEST UNIT READY on a unit that is not ready) is not a transport error and gets no reset.
With the kernel command line `ocarina.self_test=faults` the first command after probe gets a command block with a bad
signature, which QEMU's `usb-storage` stalls, so the recovery path runs on every `make test`.

**Hot-unplug:** disconnect calls `block_device_unregister()`, which waits for the request in flight, clears the slot
(later I/O on it fails) and lets the slot be reused, then the driver frees its DMA page and state.

After `make iso`, run `bash tools/test/hardware/usb_large_disk.sh` on a host with sparse file support.
The QEMU test probes a temporary 3 TiB disk, reads and writes at LBA 2^32, verifies the low sector
is unchanged, and checks node removal and stale descriptors after a QMP unplug.

Missing: more than one LUN, UAS (USB Attached SCSI),
a USB port reset when the Bulk-Only reset itself fails, resetting the host side data toggle after `CLEAR_FEATURE` on an
endpoint that did not stall (Linux `usb_reset_endpoint`; QEMU does not model toggles), and unmounting a file system
whose disk was pulled (the mount stays, and its I/O fails).

## Bluetooth (HCI over USB)

`bluetooth_usb_driver` binds interface class E0, subclass 01, protocol 01. HCI commands go to the control endpoint
as class requests (`bmRequestType` 0x20). Events arrive on the interrupt IN endpoint and are reassembled across
packets using the event header's length. Probe sends HCI Reset and Read BD_ADDR and logs the address.
`bt_scan()` runs a general inquiry (LAP 0x9E8B33, about 5 s) and collects Inquiry Result, Inquiry Result with
RSSI and Extended Inquiry Result events into `bt_dev_t` (address, name from the extended inquiry data, type from
the class of device, RSSI). `bt_init()` only checks for PCI Bluetooth controllers (class 0D/11) through the
shared PCI driver. Nearly every PC Bluetooth controller, including those on M.2 Wi-Fi combo cards, is a USB device.

**Untested:** QEMU has no Bluetooth device (`qemu-system-x86_64 -device help` in 8.2 lists none), so this code has
never seen hardware. Test it with a real USB dongle passed through, or on bare metal.

Out of scope for now:

- **Vendor firmware.** Intel controllers (`ibt-*.sfi` through vendor commands 0xFC05/0xFC09) and most Realtek
  controllers (`rtl_bt/*.bin` through 0xFC20) report class E0/01/01 but need a firmware download before they work
  properly. The probe logs a hint when HCI Reset or Read BD_ADDR fails.
- Pairing (`bt_pair`/`bt_unpair` return -1), ACL data on the bulk endpoints, L2CAP, HID over Bluetooth, audio and
  Bluetooth LE scanning.

## Testing

`make test` step 4 boots q35 with `qemu-xhci`, `usb-kbd` and `usb-mouse` and expects `[xHCI] controller ready`,
`[USB] HID keyboard ready` and `[USB] HID mouse ready`. Step 11 adds `usb-storage` and `usb-tablet`: the block
layer's sector 0 read and sector 1 write on `sdb`, the tablet's evdev node with its two absolute axes, the HID parser
self-test, and a QMP `device_del` of both that must log their removal ([../testing.md](../testing.md)). Step 17
forces the Bulk-Only reset recovery (above) and checks that the retried read returns the disk's signature. Hubs were
checked by hand with:

```bash
qemu-system-x86_64 -machine q35 -m 1G -cdrom ocarina.iso -serial stdio -monitor telnet::4444,server,nowait \
    -device qemu-xhci,id=xhci -device usb-kbd,bus=xhci.0,id=keyboard \
    -device usb-hub,bus=xhci.0,port=3 -device usb-kbd,bus=xhci.0,port=3.2 \
    -drive file=disk.img,if=none,id=usbdisk,format=raw -device usb-storage,bus=xhci.0,drive=usbdisk
# then in the monitor: device_del keyboard, device_add usb-kbd,bus=xhci.0, sendkey a, mouse_move 10 10
```

## System sleep
Suspend parks the USB thread between jobs (`usb_bus` suspend: the thread finishes its current job, then waits; new hot-plug
work queues up). For s2idle the controller keeps running with its PCI function in D0 (`wakeup_armed`), so a key press
wakes the system. For S3 it is halted. Resume checks the controller: if it still runs with the same `DCBAAP` and
without `CNR` or `HCE`, the thread just goes on. Otherwise (always after S3) it is reset and its command, event and
scratchpad memory programmed again, every slot is freed, devices behind hubs are detached, and every root-port device
is reset and checked against its saved device descriptor. A match gets `SET_CONFIGURATION` and each interface driver's
`reset_resume` (HID: boot protocol, idle rate and the interrupt endpoint; hub: port power and a fresh look at every port;
mass storage: bulk endpoints and `TEST UNIT READY`), keeping its `/dev` nodes. USB audio and UVC cameras have no `reset_resume` yet: they are
detached (their ALSA card or `/dev/video` node reports a disconnect) and enumerated again. A mismatch or a failure detaches the
device and enumerates the port as new, which also finds devices plugged in while asleep. Step 30 checks both
([sleep.md](sleep.md)).

## Isochronous streams

The xHCI streaming path queues periodic packets, delivers completions in order and
cancels outstanding transfers on stop or disconnect. Run `make iso` followed by
`bash tools/test/hardware/usb_stream.sh` for QEMU usb-audio OUT. The test crosses the transfer
ring twice, checks stop, a short packet and underrun, and unplugs the device under load.
USB audio (`kernel/drivers/audio/usb/`, [audio.md](audio.md#usb-audio-usb-ticket-h05)) streams OUT, IN and feedback
endpoints on it, and smoke step 31 checks IN streams through a usbredir device; UVC cameras
([camera.md](camera.md)) stream video IN on it (smoke step 32). `usb_stream_close` drops the endpoint
under the xHCI lock, which also detaches its event handler, so no callback runs after the stream is freed.
