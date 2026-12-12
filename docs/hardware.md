# Hardware support

Status as of 2026-12-12. ✅ works and is covered by `make test` · 🟡 detected only (no data path) · ❌ missing.

## Matrix
| Class | Device | Status | Notes |
|-------|--------|--------|-------|
| Platform | x86_64 GDT/TSS (per CPU), IDT, PIT | ✅ | the PIT only calibrates the LAPIC timer; the 8259 PIC is masked |
| Platform | Local APIC, IOAPIC, LAPIC timer, MSI/MSI-X | ✅ | ISA IRQs go through the IOAPIC with MADT overrides; the LAPIC timer drives the 100 Hz tick. The MSI/MSI-X API was checked by hand, and no driver uses it yet. See [drivers/platform.md](drivers/platform.md) |
| Platform | ACPI tables (MADT, FADT, MCFG, HPET), power off/reboot | ✅ | no AML interpreter: S5 comes from a DSDT scan; no `_PRT` (so no PCI INTx) and no SCI events |
| Platform | SMP (multiple cores) | 🟡 | every CPU starts and initializes (q35 `-smp 4`), but threads run on the bootstrap CPU only |
| Platform | HPET, CMOS RTC | ❌ | the HPET address is parsed only |
| Bus | PCI configuration space | ✅ | shared driver `hal/bus/pci`: enumeration through bridges, BARs, capabilities, PCIe ECAM (MCFG) with port I/O fallback, MSI/MSI-X |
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
| Network | Bluetooth | 🟡 | needs USB + an HCI stack |
| Storage | ATA PIO | ✅ | slow, legacy |
| Storage | AHCI (SATA), NVMe, virtio-blk | ❌ | phase H3. NVMe is the norm on real PCs |
| Input | PS/2 keyboard + mouse | ✅ | |
| Input | USB: xHCI controller, HID keyboard/mouse, gamepads | ❌ | **many real PCs have no PS/2, so this is required for bare metal** |
| Audio | Intel HDA | 🟡 | controller detected, no codec or DMA |
| Audio | virtio-snd | ❌ | |

## Priority order for real hardware
1. Shared PCI/PCIe driver + APIC/IOAPIC + MSI-X + ACPI. Every other driver depends on these. Done in phase H1, except running threads on all cores.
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
