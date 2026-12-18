# Hardware and architecture audit (2026-12-16)

A read-only audit by ChatGPT of the source, driver directories, architecture docs, [hardware matrix](../hardware.md)
and [backlog](../backlog.md). No code was changed during the audit. Saved here at the owner's request as the proposal
for the hardware-first order; it is not yet merged into [roadmap.md](../roadmap.md).

Summary: the architecture is sound; the hardware layer is incomplete, above all for everyday laptop use and gaming.
Build OcarinaOs from the lowest layer upwards, with a clear completion requirement for each layer.

## 1. Development order

| Priority | Layer | Status |
|---|---|---|
| 1 | Hardware abstraction and drivers | 🟡 Partial |
| 2 | Kernel core | 🟡 Substantial |
| 3 | Linux compatibility layer (OLCL) | 🟡 Partial |
| 4 | Native graphics and Vulkan | 🟡 Partial |
| 5 | Windows compatibility (Wine, DXVK, Proton) | 🟡 Early |
| 6 | Desktop environment | 🟡 Early |
| 7 | Application installation and permissions | 🟡 Early |
| 8 | macOS compatibility | 🔴 Future |

Layers depend on each other (GPU drivers need kernel memory management and the driver compatibility layer); build those
dependencies when needed, but keep hardware as the primary milestone.

## 2. Hardware feature checklist

🟢 implemented with documented tests (often QEMU) · 🟡 partial, or physical validation outstanding · 🔴 missing.

### CPU and motherboard
| Feature | Status |
|---|---|
| x86-64, multicore, APIC/IOAPIC, MSI/MSI-X, PCI/PCIe discovery, ACPI interpreter, hardware timers | 🟢 |
| CPU idle states, Intel and AMD frequency management, temperature monitoring, automatic fan management | 🟡 |
| Intel VT-d / AMD-Vi IOMMU, PCIe advanced error recovery, TPM 2.0, full motherboard sensors | 🔴 |

The Linux driver DMA bridge uses physical addresses directly: IOMMU isolation is a major outstanding requirement for
modern hardware and device security.

### GPU and display
| Feature | Status |
|---|---|
| Firmware framebuffer, VirtIO GPU 2D, VirGL, Venus, CPU software rendering | 🟢 |
| DRM/KMS infrastructure, GPU memory management | 🟡 |
| AMD, NVIDIA and Intel native acceleration; multiple physical monitors; hybrid GPU switching; external GPU; HDMI/DP hotplug on native GPUs; native brightness; video decode/encode; HDR; VRR/FreeSync; native GPU power management; GPU hang recovery | 🔴 |

The largest hardware task. None of the three physical GPU families is fully supported.

### Audio
| Feature | Status |
|---|---|
| Intel HD Audio playback, virtual audio | 🟢 |
| ALSA interfaces, internal speakers, analog headphones and microphone, volume controls | 🟡 |
| Headphone detection and switching, USB headphones/microphones/DACs, Bluetooth audio, HDMI/DP audio, digital laptop microphones, Intel SOF/SoundWire, surround configuration | 🔴 |

The microphone test only checks capture DMA with silence, not that a real microphone records.

### Input
| Feature | Status |
|---|---|
| PS/2 and USB keyboard and mouse, USB gamepad and joystick, generic HID parsing | 🟢 |
| Full wheel and extra buttons, keyboard LEDs and repeat, laptop Fn keys | 🟡 |
| Precision touchpad, I²C HID, multitouch gestures, touchscreen, palm rejection, keyboard backlight, Bluetooth input, force feedback, fingerprint reader | 🔴 |

### USB and external connections
| Feature | Status |
|---|---|
| xHCI, discovery, hubs, hotplug, flash drives | 🟢 |
| External hard drives | 🟡 |
| Storage over 2 TB, UAS, isochronous transfers, printer class, USB Audio 1/2, USB Video Class, USB-C PD, DP Alt Mode, USB4/Thunderbolt, docking stations, EHCI/OHCI/UHCI | 🔴 |

Isochronous transfers come first: webcams, microphones and other real-time USB devices depend on them.

### Storage
| Feature | Status |
|---|---|
| NVMe, AHCI, IDE, VirtIO disk, USB mass storage, flush | 🟢 |
| TRIM/discard, storage suspend/resume, NVMe performance | 🟡 |
| SATA NCQ and hotplug, SD/microSD readers, eMMC, CD/DVD, SMART monitoring, hardware RAID | 🔴 |

The ext4 issue seen earlier stays a separate filesystem verification task.

### Networking and wireless
| Feature | Status |
|---|---|
| e1000, e1000e (virtual), RTL8139, VirtIO net, WPA2/WPA3 virtual tests | 🟢 |
| I217/I219, I225/I226, RTL8111/RTL8125, Intel/Realtek/MediaTek Wi-Fi, physical Wi-Fi validation, Bluetooth discovery | 🟡 |
| Bluetooth pairing/audio/input/file transfer, Wi-Fi hotspot, reconnect after sleep, 4G/5G | 🔴 |

The standard kernel has limited Wi-Fi; the Linux-compatibility build has more.

### Camera, printer and peripherals
All 🔴: USB and built-in webcams, V4L2, camera privacy controls, USB and network printers, IPP-over-USB, CUPS,
scanners, multifunction printers, MTP, smart card readers, IR authentication cameras. Printing needs kernel device
support and distribution-level printing services.

## 3. Laptop support and sleep
| Feature | Status |
|---|---|
| Shutdown, restart, power and sleep button detection | 🟢 |
| CPU idle saving, battery detection/percentage, charger detection, critical battery shutdown, lid detection, ACPI brightness, thermal management, fan control, device suspend/resume framework | 🟡 |
| S3 suspend to RAM, S0ix Modern Standby, S4 hibernate, hybrid sleep, sleep on lid close, wake on lid open, wake by keyboard/mouse, Wake-on-LAN, idle sleep, battery saver, per-device runtime PM, charge limits, docking | 🔴 |

Today [kernel/power/device_power.c](../../kernel/power/device_power.c) only runs a development test that suspends and resumes
devices; the machine never enters a real sleep state. Real sleep needs: freeze applications, flush filesystems, suspend
GPU/USB/audio/storage/network, save CPU and hardware state, enter a low-power state, wake on an authorised event,
restore hardware and applications, return to the lock screen with the session intact. Hibernate also needs memory
saved to and restored from disk.

## 4. Folder architecture
The kernel / distribution split is right. The main improvement is a clearer split between hardware drivers,
hardware-independent kernel services and application compatibility. Proposed long-term layout:

```
kernel/
  arch/x86_64/
  hal/{cpu,platform,bus,interrupts,dma,iommu,firmware}/      shared hardware infrastructure
  drivers/{gpu/{amd,nvidia,intel,virtio},audio,input,storage,network,wifi,bluetooth,usb,camera,printer,sensors,power}/
  device/ power/ core/ mm/ sched/ block/ vfs/ net/ drm/ security/ ipc/ lib/
  driver_compatibility/linux/                                 today kernel/linux_compatibility/
  compatibility/{linux,windows,macos}/                         application ABIs (OLCL stays here)
distribution/
  boot/ graphics/ userspace/ desktop/ services/ applications/ installer/ packages/
  compatibility/{wine,proton,darling}/
third_party/ tools/ tests/ docs/ build/
```

| Today | Recommendation |
|---|---|
| `kernel/hal/` | separate physical drivers from shared hardware infrastructure, step by step |
| `kernel/linux_compatibility/` | rename to `driver_compatibility/linux/` |
| `kernel/compatibility/linux/` | keep as OLCL, the Linux application ABI |
| `kernel/wayland/` | finish the move to userspace |
| `kernel/clipboard/` | move clipboard work into userspace |
| `kernel/device/power.c` | grow into a dedicated power-management subsystem |
| `distribution/userspace/` | separate system services, desktop and applications |
| ISO and disk images in the root | collect generated artifacts under `build/` |
| `.o` and `.d` next to sources | out-of-tree build directory |

No big-bang migration: every move must keep the build working.

## 5. Hardware roadmap (proposed)
| Phase | Deliverable |
|---|---|
| HW-01 | Hardware architecture, driver lifecycle, device management |
| HW-02 | PCIe, DMA, IOMMU, interrupts, hardware recovery |
| HW-03 | Storage reliability, advanced NVMe, SATA, removable storage |
| HW-04 | USB infrastructure, isochronous transfers, USB-C |
| HW-05 | Keyboard, mouse, touchpad, touchscreen, controllers |
| HW-06 | Speakers, headphones, microphones, USB audio |
| HW-07 | Webcams, printers, scanners, external peripherals |
| HW-08 | Ethernet, Wi-Fi, Bluetooth |
| HW-09 | AMD, NVIDIA, Intel native GPU acceleration |
| HW-10 | Battery, thermal management, brightness |
| HW-11 | Sleep, wake, hibernation, runtime power management |
| HW-12 | Physical hardware validation and regression tests |
| KERNEL | Remaining kernel functionality |
| OLCL | Complete Linux application compatibility |
| WINDOWS | Wine, DXVK, VKD3D, Proton, Steam |
| DESKTOP | Desktop, installer, permissions, application store |
| MACOS | Darwin and macOS application compatibility |

Every new driver gets suspend, resume, shutdown and error handling from the start, so laptop sleep needs no rewrites.

## 6. When is hardware complete?
Define a supported hardware matrix; every listed device must pass real validation. A driver is complete only after:
detection and initialization, normal operation, invalid input and error handling, resource cleanup and leak checks,
hotplug where it applies, suspend and resume, shutdown and restart, physical hardware verification, regression tests.
QEMU stays the fast development environment; physical hardware is the final acceptance requirement.

## 7. Documents reviewed
[hardware.md](../hardware.md), [hardware-test-checklist.md](../hardware-test-checklist.md),
[architecture.md](../architecture.md), [driver-model.md](../drivers/driver-model.md),
[linux-driver-compatibility.md](../drivers/linux-driver-compatibility.md), [backlog.md](../backlog.md).
Some older backlog entries contradict newer code; they should be merged into one authoritative hardware checklist.
