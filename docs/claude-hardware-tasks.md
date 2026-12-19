# Hardware tasks for Claude

Start with one ticket per worker. The first four can run in parallel. Work from the reorganized local
`main` tree, not the older GitHub snapshot. Inspect uncommitted changes first. Keep other work intact.
Use the paths below as ownership boundaries. Agree on shared header and build changes before integration.
Use separate build outputs for concurrent runs. Keep desktop policy and application compatibility out of this round.

Codex no longer works on this tree (2026-12-18); its areas (`kernel/power/`, `kernel/hal/bus/pci*`,
`kernel/driver_compatibility/`, `kernel/drivers/gpu/`, `kernel/drm/`) are open to the Claude workers. Driver-specific
power callbacks belong to the driver owner. Do not start a second system sleep implementation.

All shortened driver paths below are relative to `kernel/`.

## Integrated work on local main

This table records the first five workstreams. The other tickets below remain a development queue.
Use `make iso` before the QEMU checks. Each check identifies its scope.

| Ticket | Integrated and tested | Outstanding |
|---|---|---|
| H01 | `bash tools/test/hardware/usb_stream.sh` exercises xHCI isochronous OUT, wrap, cancellation, short packets, underrun and unplug. | Validate IN and OUT with physical devices. |
| H02 | `bash tools/test/hardware/i2c_hid.sh --qemu` checks a host adapter and ACPI discovery with a synthetic SSDT. | Read a real laptop descriptor and verify interrupt delivery and timeout recovery. |
| H03 | `bash tools/test/hardware/hardware_routes.sh` checks simulated jack selection plus QEMU HDA playback. | Confirm physical signal, gain and unplug behavior. |
| H04 | The same script checks QEMU 82574L DHCP recovery after a link bounce. `bash tools/test/hardware/pci_resume.sh` pings the gateway before suspend and after each of two device power cycles. | Test the PCH path on actual I217/I218/I219 hardware. |
| H24 | Smoke step 28 checks ext4 and raw handles after QEMU USB replacement and compares the replacement image byte for byte. | Removal leaves a disconnected mount. Automatic unmount is separate work. |
| H25 | Smoke step 33 runs 16 threads per disk on an NCQ SATA, a non-NCQ SATA and an NVMe disk at once (16 NCQ commands in flight) and checks the images on the host; step 34 kills QEMU during write, flush, commit and finds every committed record; steps 6 and 20 drain the queues through device suspend and resume cycles. | Block device files read, write and poll without the kernel lock; block ioctls, disk registration and removal still take it, and NVMe overlaps only 2 requests from 16 readers in QEMU (backlog BLK-1). |
| H26 | Step 30: 32 NCQ slots, out-of-order completion, an injected read error (log page 10h, COMRESET, retries), a dropped command recovered after `io_timeout`, `libata.force=noncq` and `queue_depth` fallback. | QEMU has no log page 10h: read it from a real SATA disk. |
| H27 | Step 32: sysfs delete removes a mounted disk, old handles get EIO, a SCSI host scan brings it back with new nodes. | QEMU cannot hot-plug AHCI: unplug a disk on a hot-plug port of a real board (PhyRdy and COMINIT interrupts). |
| H28 | Step 30: four queue pairs, each used and interrupted on its own CPU, every queue wraps, a dropped command resets the controller and the retried read returns the right data. | None in QEMU. |
| H29 | Step 33: SG_IO and `HDIO_DRIVE_CMD` SMART (status, data, thresholds) and `NVME_IOCTL_ADMIN_CMD` Identify and health log against QEMU's known temperature; a critical warning set over QMP shows; state changes are refused. | None in QEMU. |
| H34–H37 | Smoke step 37 runs Linux `net/bluetooth` on the shim with two BlueZ `btvirt` controllers: power, discovery, pairing with consent and rejection, L2CAP, RFCOMM, reconnect, unpairing, HIDP keyboard and mouse with release on disconnect ([drivers/bluetooth.md](drivers/bluetooth.md)). | USB adapters (`btusb`, needs a shim USB core), SCO audio, the AX201 checks (PHYSICAL HARDWARE REQUIRED). |

GPU diagnostics are [documented separately](drivers/gpu-testing.md). The [power test](drivers/sleep.md)
now freezes Linux tasks around device suspend and resume. It does not enter firmware sleep.

## Four independent starting points

| ID | Owner and scope | Acceptance test |
|---|---|---|
| H01 | USB host, `kernel/drivers/usb/xhci*` and USB core. Implement scheduled isochronous IN and OUT transfers with bounded cancellation. | Stream across ring wrap, inject short packets and missed intervals, then unplug under load. No DMA to freed memory. |
| H02 | Laptop input, new `kernel/drivers/i2c/`. Enumerate ACPI I²C controllers and implement one named controller family. | Read a real HID descriptor and handle a missing target, timeout, cancellation and reset. Record controller and peripheral IDs. |
| H03 | Analog audio, `kernel/drivers/audio/hda*`. Detect jack events and switch output and input routes. | Play to speakers, plug and unplug headphones, record a known tone through a headset mic, and verify gain and mute. |
| H04 | Network, `kernel/drivers/network/e1000e*`. Complete PHY setup and link recovery for one supported Intel PCH controller. | Acquire a lease, unplug and reconnect, then exchange packets after a device power cycle. Record PCI ID and link speed. |

## USB and external devices

The USB worker owns core changes. After H01, publish the stream interface before assigning H05 and H06.

| ID | Task | Acceptance test |
|---|---|---|
| H05 | USB Audio Class 1 then 2, `drivers/audio/` | ALSA playback and capture on a USB headset and DAC. Check sample rates, drift and removal during recording. |
| H06 | USB Video Class and V4L2, `drivers/camera/` | Negotiate a format, stream frames through mmap, stop and unplug. Reject invalid descriptors and frame sizes. |
| H07 | USB printer transport, `drivers/printer/` | Identify interfaces, send a test page and report offline, paper-out and disconnect errors. Keep CUPS in userspace. |
| H08 | USB HID boot devices, `drivers/usb/usb_hid*` | Keyboard LED updates, release on detach, wheel and side buttons using the correct report protocol. Test ordinary three-byte mice too. |
| H09 | USB storage, `drivers/usb/usb_storage*` | Enumerate multiple LUNs, isolate failures per LUN and rerun `tools/test/hardware/usb_large_disk.sh`. |
| H10 | USB Attached SCSI after host stream support | Queue concurrent reads on a disposable disk, abort a command and recover after reset without misdirected writes. |
| H11 | USB hub and controller power callbacks after H01 | Suspend with a keyboard and disk attached, restore rings and endpoints, then enumerate a newly attached device. ✅ Done 2026-12-18 (hw-power, with PWR-6): xHCI suspend/resume, reset-resume of root devices, re-enumeration; step 30 attaches a USB disk during S3 ([usb.md](drivers/usb.md#system-sleep)). |
| H12 | USB-C connector and power reporting, `drivers/typec/` | Detect plug orientation, roles and negotiated power on ACPI UCSI hardware. Verify reconnect and unsupported firmware handling. |
| H13 | Docking after H12 | Enumerate USB, Ethernet and audio on dock attach and remove stale devices on detach. Coordinate display routing with the GPU owner. |

## Laptop input and platform devices

| ID | Task | Acceptance test |
|---|---|---|
| H14 | HID over I²C after H02, `drivers/input/` | Reset, read descriptors, process interrupt reports and recover after a device cycle on a laptop. |
| H15 | Precision touchpad after H14 | Emit independent multitouch slots, correct coordinates and click events. Verify two-finger scrolling in libinput. |
| H16 | Touchscreen and pen after H14 | Track simultaneous contacts, pressure and release without phantom touches. |
| H17 | Laptop function keys, `hal/platform/acpi_events.c` | Report brightness, volume, mute and airplane-mode keys exactly once through evdev. Preserve lid and power events. |
| H18 | Keyboard backlight, `drivers/input/` | Enumerate levels on a named laptop, apply valid levels, reject invalid values and restore the last setting. |
| H19 | Battery and charger, `hal/platform/acpi_power_supply.c` | Compare AC and battery readings with firmware, handle unknown units, charge changes and a second battery. |
| H20 | ACPI thermal zones and fans, `hal/platform/thermal.c` | Inject trip crossings and sensor errors. Verify hysteresis, passive cooling and safe fallback without heating a real machine. |
| H21 | CPU frequency, `hal/platform/cpu_frequency*` | Validate Intel HWP and AMD CPPC separately under load and on battery. Report unsupported controls explicitly. |
| H22 | Embedded controller, `hal/platform/acpi_embedded_controller.c` | Deliver concurrent lid and charger events, recover from timeouts and show no interrupt storm. Coordinate with H17 and H19. |
| H23 | SD and microSD, `drivers/storage/sdhci*` | Detect insert and eject, read and write disposable cards, reject writes to protected media and recover from removal. |

## Storage and reliability

| ID | Task | Acceptance test |
|---|---|---|
| H24 | Mounted disk removal, `kernel/block/` and `kernel/vfs/` | Unplug a mounted disk, reuse its slot and prove old filesystem handles cannot access the new disk. Preserve USB raw-node tests. |
| H25 | Block queues after H24 | Run concurrent requests on two disks, preserve flush ordering and drain requests before suspend and removal. |
| H26 | SATA NCQ after H25, `drivers/storage/ahci*` | Complete multiple slots out of order, recover a timed-out slot and verify data across queue wrap. |
| H27 | SATA hotplug after H24 and H26 | Reconnect a disk under QEMU AHCI and on a hotplug-capable port. Confirm partition and device-node replacement. |
| H28 | NVMe multiqueue after H25, `drivers/storage/nvme*` | Run simultaneous I/O, wrap queues and inject a controller timeout. Verify readback after reset. |
| H29 | Disk health reporting | Expose read-only NVMe health and ATA SMART information. Compare temperature and error counts against a known reference. |
| H30 | VirtIO block power callbacks with transport owner | Recreate queues and repeat reads and flushes after a device cycle. Avoid edits to shared VirtIO code without coordination. ✅ Done 2026-12-18 (hw-power, with PWR-6): `virtio_transport_restore`/`_restore_queue`, virtio-blk, -net and -snd resume; step 30 writes and reads virtio-blk after every S3 and s2idle cycle. virtio-gpu stays with the GPU worker. |

## Wireless, Ethernet and sound

| ID | Task | Acceptance test |
|---|---|---|
| H31 | Realtek RTL8111/8168/8125, `drivers/network/realtek/r8169/r8169.c` | Validate each supported revision independently, including interrupts, cable reconnect and sustained bidirectional traffic. |
| H32 | Intel I225/I226, `drivers/network/intel/igc/igc.c` | Check link negotiation, packet integrity, interrupt recovery and device resume at supported speeds. |
| H33 | Wi-Fi hardware validation, `drivers/wifi/` and dedicated tests | Record firmware and IDs for Intel, Realtek and MediaTek separately. Scan, associate, DHCP, transfer and reconnect. Report driver bridge gaps to Codex. |
| H34 | Bluetooth transport, Linux `btusb` through `kernel/driver_compatibility/linux/` | Power, reset, scan and remove a USB adapter. Verify firmware loading and bounded retries. |
| H35 | Bluetooth pairing after H34 | Implement L2CAP and pairing support with explicit consent. Verify reconnect, rejection and removal of stored bonds. |
| H36 | Bluetooth input after H35 | Pair a keyboard and mouse and release held keys on disconnect. |
| H37 | Bluetooth audio after H35 | Validate stereo playback and a separate two-way headset profile. Check switching and reconnect. |
| H38 | HDA power restoration after H03 | Rebuild DMA streams and routes, restore mute and volume, then verify playback and capture after repeated cycles. |
| H39 | Digital laptop microphones, `drivers/audio/` | Identify one supported DSP and firmware combination. Demonstrate capture of a reference tone on that laptop. |
| H40 | HDMI and DisplayPort audio after GPU interface agreement | Parse ELD, select supported formats and restore sound after monitor disconnect and reconnect. |

## Evidence required for each ticket

- Report exact files, commands, results, remaining risks and the tested device or emulator model.
- Use PASS, FAIL, SKIP or PHYSICAL HARDWARE REQUIRED per check. Label simulated results explicitly.
- Test success, unsupported devices, errors, cleanup and repeated use. Include hotplug and power cycles where applicable.
- Use disposable images for destructive storage tests. Never run raw write tests against the host disk.
- Run targeted checks while developing. Run integrated regressions before release. Keep a ticket open until its acceptance tests pass.
- A virtual device cannot validate a physical controller. Document real results with firmware, hardware IDs and reproducible steps in `docs/hardware-test-checklist.md`.
