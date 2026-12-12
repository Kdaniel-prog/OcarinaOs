# Hardware support

Status as of 2026-12-12. ✅ works and is covered by `make test` · 🟡 detected only (no data path) · ❌ missing.

## Matrix
| Class | Device | Status | Notes |
|-------|--------|--------|-------|
| Platform | x86_64 GDT/TSS, IDT, 8259 PIC, PIT | ✅ | |
| Platform | Local APIC / IOAPIC, MSI/MSI-X | ❌ | needed for SMP and modern device interrupts |
| Platform | ACPI tables (MADT, FADT, MCFG), power off/reboot | ❌ | only the QEMU port-0x604 shutdown exists |
| Platform | SMP (multiple cores), HPET, CMOS RTC | ❌ | |
| Bus | PCI configuration space | ✅ | shared driver `hal/bus/pci` (enumeration, BARs, capabilities). PCIe ECAM + MSI-X: phase H1 |
| Display | Firmware framebuffer (Limine GOP/VBE) | ✅ | |
| Display | Bochs BGA (QEMU `-vga std`) | ✅ | |
| Display | VirtIO-GPU 2D (QEMU `-vga virtio`) | ✅ | UEFI needs `virtio-vga`. Bare `virtio-gpu-pci` gives OVMF no framebuffer |
| Display | VirtIO-GPU 3D (virgl/Venus), DRM/KMS `/dev/dri` | ❌ | phase H6 |
| Display | AMD Radeon, NVIDIA GeForce, Intel graphics | ❌ | see "GPU drivers" below |
| Network | Intel e1000 (82540EM, QEMU default) | ✅ | DHCP lease verified in tests |
| Network | Realtek RTL8139 | 🟡 | |
| Network | virtio-net | ❌ | best QEMU performance |
| Network | Realtek RTL8111/8168/8125, Intel I219 (e1000e) / I225/I226 (igc) | ❌ | **most common onboard Ethernet on real PCs** |
| Network | Wi-Fi (Intel AX2xx etc.) | 🟡 | needs the vendor firmware + an 802.11/WPA stack |
| Network | Bluetooth (HCI over USB) | 🟡 | HCI Reset, Read BD_ADDR, inquiry behind `bt_scan()`. **Untested**: QEMU has no Bluetooth device. No pairing, L2CAP or vendor firmware (Intel/Realtek). See [drivers/usb.md](drivers/usb.md) |
| Storage | ATA PIO | ✅ | legacy primary IDE channel, 28-bit LBA; checked by hand with an IDE disk, not in `make test` ([drivers/storage.md](drivers/storage.md)) |
| Storage | Block device layer (`kernel/block`) | ✅ | registry, bounce-buffered sector I/O, boot self-test of sector 0 |
| Storage | AHCI (SATA) | ✅ | HBA reset, READ/WRITE DMA EXT, polled. No ATAPI, no NCQ |
| Storage | NVMe | ✅ | admin queues + one I/O queue pair, PRP lists, polled. **The norm on real PCs** |
| Storage | virtio-blk | ✅ | modern virtio-pci transport, one polled queue |
| Input | PS/2 keyboard + mouse | ✅ | |
| Input | USB HID boot keyboard + mouse | ✅ | verified in tests (`usb-kbd`, `usb-mouse`); feeds the PS/2 input path and `/dev/input/event*`. No autorepeat or LEDs yet |
| Input | USB gamepads, tablets, other report-protocol HID | ❌ | needs a HID report descriptor parser |
| USB | xHCI host controller, hubs, hotplug | ✅ | polled from `kernel_services_thread` until MSI exists. Hubs and hotplug verified by hand. See [drivers/usb.md](drivers/usb.md) |
| USB | Mass storage (Bulk-Only + SCSI) | 🟡 | read-only `usb_storage_read_sectors()`, verified by hand with `usb-storage`; not yet hooked into the block layer |
| Audio | Intel HDA | ✅ | CORB/RIRB, widget graph walk, BDL playback + capture DMA, volume. Polled, no `/dev/snd` yet ([drivers/audio.md](drivers/audio.md)) |
| Audio | virtio-snd | ❌ | |

## Priority order for real hardware
1. Shared PCI/PCIe driver + APIC/IOAPIC + MSI-X + ACPI. Every other driver depends on these.
2. xHCI + USB HID, so keyboard and mouse work on modern PCs.
3. NVMe + AHCI, so the system can install to a real disk.
4. RTL8111/8125 + Intel I219/I225, which cover most onboard Ethernet.
5. HDA codec + DMA for audio.
6. GPU (below). After that, Wi-Fi.

## GPU drivers (AMD, NVIDIA, Intel)
These are the largest drivers in any OS. Linux's amdgpu alone is several million lines, mostly generated register
headers, and it needs vendor firmware blobs. Writing them from scratch is not realistic.
The proven approach is **FreeBSD's LinuxKPI**: a layer that implements the Linux kernel's internal APIs (DRM, DMA, PCI,
workqueues, …). FreeBSD runs Linux's amdgpu and i915 drivers through this layer almost unmodified.
OcarinaOs follows the same plan (phase H7). Wi-Fi drivers (Intel `iwlwifi`, Realtek `rtw88/rtw89`, MediaTek `mt76`) go through the same layer, as on FreeBSD:

| Vendor | Kernel driver (through the shim) | Userspace (Vulkan / OpenGL) |
|--------|----------------------------------|-----------------------------|
| AMD | Linux `amdgpu` + AMD firmware | Mesa RADV / radeonsi |
| Intel | Linux `i915` / `xe` | Mesa ANV / iris |
| NVIDIA | NVIDIA open kernel modules (Turing and newer) | Mesa NVK, or NVIDIA's proprietary userspace |

Until then, 3D runs in QEMU through VirtIO-GPU, which uses the host's GPU.
