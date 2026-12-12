# USB and Bluetooth (phase H2)

USB is how keyboards and mice reach modern PCs, many of which have no PS/2 port.
The stack is an xHCI host controller driver, a small USB core, and class drivers for HID, hubs, mass storage and
Bluetooth.

| File | Role |
|------|------|
| `hal/usb/xhci.c/h` | xHCI host controller: rings, slots, root ports, transfers |
| `hal/usb/usb.c/h` | USB core: enumeration, configuration, class driver dispatch, hotplug, `usb_poll()` |
| `hal/usb/usb_hid.c/h` | HID boot protocol keyboards and mice |
| `hal/usb/usb_hub.c/h` | USB 2 and USB 3 hubs |
| `hal/usb/usb_storage.c/h` | Mass storage: Bulk-Only Transport + SCSI, read-only |
| `hal/net/bluetooth.c/h` | Bluetooth HCI over USB behind the `bt_*` API |

## Polling model (until MSI exists)

There is no interrupt infrastructure yet, so the controller runs with interrupts off and `usb_poll()` is called
from `kernel_services_thread` (`kernel/core/main.c`) on every loop:

1. The first call finds every xHCI controller (PCI class 0C/03/30) and starts it. Doing this in the thread rather
   than in `kmain` matters: interrupts are on there, so `tick_count` advances and every wait has a real timeout.
2. Every call drains up to 64 event TRBs per controller. When nothing happened, that is a single memory read.
3. Root port changes (from Port Status Change events) attach or detach devices.
4. Each class driver's `poll` hook does deferred work: hub port changes, restarting endpoints after errors.

Enumeration and synchronous transfers wait with `xhci_wait_for_flag()`, which processes events and calls
`sched_yield()` between checks, with timeouts in 10 ms ticks. Hotplug therefore pauses the services loop (network
polling) for the few tens of milliseconds a device needs to enumerate.

**Switching to MSI/MSI-X** (phase H1) is small: enable the interrupter (`IMAN.IE`, `USBCMD.INTE`), point the
MSI-X vector at a handler that calls `xhci_process_all_events()`, and replace the yield loop in
`xhci_wait_for_flag()` with a wait queue that the handler wakes. Transfer callbacks already run from event
processing and never wait, so they can run in the interrupt bottom half unchanged.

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
- **Root ports:** USB 3 ports enable themselves after link training. USB 2 ports get a port reset. The speed comes
  from `PORTSC`.

DMA memory comes from `pmm_alloc_contiguous`. The driver assumes the controller can address 64 bits (`AC64`),
which is true for QEMU and practically every real xHCI controller.

## Enumeration (USB core)

`usb_device_attach()`: compute the route string and transaction translator (low/full-speed devices behind a
high-speed hub), Enable Slot and Address Device, read the first 8 bytes of the device descriptor to learn the
endpoint 0 packet size (Evaluate Context when it differs), read the device descriptor and the full configuration
descriptor, parse interfaces (alternate setting 0) and endpoints, Set Configuration, then offer each interface to
the class drivers in `class_drivers[]` by interface class. A driver's `probe` returns its state or NULL.

`usb_device_detach()` removes children first, then disables the slot (so no callback can fire any more), then
calls each driver's `disconnect`.

## HID: keyboards and mice

Boot protocol only (interface subclass 1, protocol 1 keyboard or 2 mouse): `SET_PROTOCOL(boot)`, `SET_IDLE(0)`,
then the interrupt IN endpoint is polled by the controller.

- **Keyboard:** each 8-byte report lists the keys held. The driver turns differences into scancode set 1
  bytes (0xE0 prefix for extended keys) and feeds `keyboard_process_scancode()` in `hal/input/kbd.c`, the same path
  as PS/2. Users of `kbd_poll()` and `/dev/input/event0` therefore see USB keys with no extra code.
- **Mouse:** buttons and relative X/Y go to `mouse_process_motion()` in `hal/input/mouse.c`, the same path as PS/2
  (cursor, callbacks, `/dev/input/event1`).
- The PS/2 IRQ handlers share these paths, so USB input runs with interrupts disabled for the call.

Missing: key autorepeat (`EV_REP`), keyboard LEDs (Caps Lock via `SET_REPORT`), the wheel, and report protocol
devices. Report protocol needs a HID report descriptor parser, which also unlocks gamepads, absolute pointers
(QEMU `usb-tablet`) and multimedia keys. The evdev key codes are the set 1 codes the PS/2 driver already pushes;
extended keys share codes with their keypad twins, the same limitation PS/2 has today.

## Hubs

Class 9: read the hub descriptor (USB 2 type 0x29, USB 3 type 0x2A), tell the controller the slot is a hub (port
count, multi-TT, TT think time), send `SET_HUB_DEPTH` for USB 3 hubs, power every port, and keep the status-change
interrupt endpoint running. Port changes are handled in `poll`: `GET_STATUS`, clear the change bits, reset newly
connected ports, then `usb_device_attach()` with the hub as parent. Up to 8 hubs, 5 tiers deep.

## Mass storage

Interface class 8, subclass 6 (SCSI), protocol 0x50 (Bulk-Only Transport). Probe runs TEST UNIT READY (with
retries), READ CAPACITY(10), and reads sector 0 to prove the path. It logs the printable start of that sector.

API for the block layer (`kernel/block/`, phase H3):

```c
int usb_storage_geometry(int device_index, uint64_t *sector_count, uint32_t *sector_size);
int usb_storage_read_sectors(int device_index, uint64_t first_sector, uint32_t sector_count, void *buffer);
```

To hook it in, register one block device per index from 0 to `USB_STORAGE_MAXIMUM_DEVICES - 1` for which
`usb_storage_geometry()` returns 0, with a read callback that calls `usb_storage_read_sectors()`. Rules:

- Call it from thread context only: it waits and yields. Callers must be serialized; the block layer's request
  queue is the natural place.
- The buffer can be any kernel memory. Data goes through a 64 KB DMA bounce buffer per device.
- Hot-unplug empties the index, and calls then return -1. When block devices become hotpluggable, the probe and
  disconnect functions are where to register and unregister them.

Missing: writes (WRITE(10)), READ CAPACITY(16) and READ(16) for disks over 2 TB, more than one LUN, UAS (USB
Attached SCSI), and the Bulk-Only reset recovery after repeated failures.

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
`[USB] HID keyboard ready` and `[USB] HID mouse ready`. Hubs, mass storage and hotplug were checked by hand with:

```bash
qemu-system-x86_64 -machine q35 -m 1G -cdrom ocarina.iso -serial stdio -monitor telnet::4444,server,nowait \
    -device qemu-xhci,id=xhci -device usb-kbd,bus=xhci.0,id=keyboard \
    -device usb-hub,bus=xhci.0,port=3 -device usb-kbd,bus=xhci.0,port=3.2 \
    -drive file=disk.img,if=none,id=usbdisk,format=raw -device usb-storage,bus=xhci.0,drive=usbdisk
# then in the monitor: device_del keyboard, device_add usb-kbd,bus=xhci.0, sendkey a, mouse_move 10 10
```
