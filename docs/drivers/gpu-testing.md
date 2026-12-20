# GPU testing: QEMU profiles, synthetic devices, VFIO passthrough and bare metal

Code: `kernel/drivers/gpu/gpu_identification.c` (adapters, vendor profiles, device-ID table, `[GPU]` boot lines),
`kernel/drivers/gpu/self_test/gpu_self_test.c` (the per-adapter checks), `kernel/drivers/gpu/self_test/gpu_synthetic_test.c` (QEMU `edu`
and `ivshmem`), `tools/gpu/qemu_gpu.sh` (QEMU machines), `tools/gpu/vfio_bind.sh` (host binding),
`tools/test/graphics/gpu_test.sh` (the suite). Driver side: [graphics.md](graphics.md); PCI helpers: [platform.md](platform.md#pci-configuration-access-kernelhalbuspcic).

**Rule:** a result from QEMU, a VirtIO GPU or a synthetic device never counts as support for a real AMD, NVIDIA or
Intel GPU. Real cards are only "verified" after a test on that card, through VFIO passthrough or a bare-metal boot.

## Running it
| Command | What it does |
|---------|--------------|
| `make test-gpu` | builds `ocarina-gpu-self-test.iso` and runs `tools/test/graphics/gpu_test.sh`: synthetic, Intel IOMMU, AMD IOMMU and virgl boots, then the physical profiles |
| `make test-gpu GPU_VFIO_DEVICES="0000:0b:00.0 0000:0b:00.1"` | adds a boot with a real card passed through (Linux host only, see below) |
| `make test` step 27 | the same suite with `--quick` (no virgl boot: step 5 covers it) |
| `tools/gpu/qemu_gpu.sh <profile> [iso]` | boots one profile with serial output on the terminal |

Every boot of the test ISO runs the checks in a kernel thread (`ocarina.self_test=gpu`) and prints one line each:
`GPU-TEST <PASS|FAIL|SKIP> <profile> <bus:device.function> <check>: <detail>`, then `GPU-TEST DONE <n> display adapters`.
The lines go to the kernel log, so they reach the serial port, `dmesg` and the recovery screen. Every boot, test or
not, logs one `[GPU]` line per display adapter (ID, name, primary display, which driver runs it).

The suite reports four kinds of result: **PASS**, **FAIL**, **SKIP** (the check does not apply or cannot run in this
setup; the detail says why) and **PHYSICAL HARDWARE REQUIRED** (`report HARDWARE` in `tools/test/boot_helpers.sh`):
every check of the `amd`, `nvidia` and `intel` profiles that no real card answered. Only FAIL fails the run. A
regression cannot hide as SKIP: the synthetic and IOMMU profiles list the checks that must PASS (`SYNTHETIC_REQUIRED`,
`IOMMU_REQUIRED`).

## Checks per display adapter
| Check | What it does | On a GPU in use (the primary display, which scans out the firmware framebuffer, or one a native driver runs) |
|-------|--------------|----------------------------------------------------------|
| `identify` | vendor, device, revision and class read back from configuration space; vendor profile | same |
| `device-id` | the ID is in the known-device table (binary search; SKIP when not listed) | same |
| `config-space` | capability list (PM, MSI, MSI-X, PCIe, Resizable BAR), command register write and read back | no writes |
| `bars` | every BAR sized with decoding off (type, 64-bit, prefetchable); register BAR of the vendor profile | addresses only, no size probe |
| `mmio` | maps one page of the register BAR uncached and reads it (NVIDIA: `PMC_BOOT_0` and its chipset field); VirtIO: writes and reads back `device_feature_select` | read only |
| `interrupts` | attaches MSI-X (else MSI), checks that the table entry or capability targets a local APIC vector, detaches | capability listed, not attached |
| `vram` | aperture BAR size and the largest Resizable BAR size; on physical cards the VRAM size itself needs the driver | primary: one framebuffer pixel written and read back through a new write-combining mapping; Resizable BAR current and largest size from the control register; driven: SKIP |
| `command-submission` | only where a driver runs: virtio-gpu control queue. Physical: SKIP (no native driver yet) | |
| `reset` | PCIe function level reset (`pci_function_reset`), then BARs and command register restored; VirtIO also loses its device status, which proves the reset reached the device. Physical: SKIP: a reset without a driver to bring the card back would leave it dead (AMD needs BACO/mode1/PSP resets anyway) | SKIP |
| `error-handling` | VirtIO: with memory decoding off the register must stop answering, and answer again once decoding is back | SKIP |

The register BAR per vendor follows the Linux drivers: AMD BAR 5 (`rmmio` since Bonaire), NVIDIA BAR 0, Intel BAR 0
(GTTMMADR); the VRAM aperture is AMD BAR 0, NVIDIA BAR 1, Intel BAR 2 (GMADR/LMEMBAR). The primary display is the
adapter with the closest BAR at or below the firmware framebuffer's physical address (BARs never overlap).

## Synthetic devices (QEMU)
QEMU cannot emulate AMD, NVIDIA or Intel GPUs. These devices exercise the same kernel paths a GPU driver uses:
| Device | QEMU option | Checks |
|--------|-------------|--------|
| idle VirtIO GPU behind a PCIe root port | `-device pcie-root-port,id=gpu_test_port,chassis=1 -device virtio-gpu-pci,bus=gpu_test_port` | full BAR sizing, MSI-X programming, FLR, decoding-off detection on a GPU no driver owns |
| `edu` (QEMU `docs/specs/edu.rst`) | `-device edu,dma_mask=0xffffffff` | identification and liveness registers, MSI delivered to a handler that sleeps on a wait queue, a factorial "command" completed by interrupt, 4 KiB DMA to and from the device, an out-of-range DMA refused with memory untouched, a lost interrupt found by timeout, FLR refused on a function without it |
| `ivshmem-plain` | `-object memory-backend-ram,id=gpu_test_vram,size=256M -device ivshmem-plain,memdev=gpu_test_vram` | a 256 MiB 64-bit prefetchable BAR mapped write-combining like a VRAM aperture; first and last page round trip |
| `intel-iommu`, `amd-iommu` | `-device intel-iommu` / `-device amd-iommu` | the firmware lists the DMAR or IVRS table, and `edu` MSI and DMA still work with the IOMMU present. Isolation is not tested: there is no IOMMU driver yet (backlog GAP-1), so the IOMMUs stay in pass-through |

`edu`'s default DMA mask is 28 bits, so the suite sets 32 bits and the test allocates its page below 4 GiB.

## QEMU profiles (`tools/gpu/qemu_gpu.sh`)
| Profile | Machine | Proves |
|---------|---------|--------|
| `virtio` | q35, OVMF, `virtio-vga` | PCI discovery, BAR and capability mapping, control queue, MSI-X completion, 2D scanout (also smoke step 3) |
| `synthetic` | `virtio` plus the synthetic devices above | the table above |
| `iommu-intel`, `iommu-amd` | `edu` with an emulated VT-d or AMD-Vi | the table above |
| `virgl` | `virtio-vga-gl`, `-display sdl,gl=on` | 3D command submission and fences through host OpenGL (also smoke step 5) |
| `venus` | `virtio-vga-gl,blob=true,hostmem=1G,venus=true` | Vulkan through host Vulkan (smoke step 13 runs Mesa on it) |
| `vfio` | KVM, `-cpu host`, std VGA console, real card on its own root port, option ROM off | the physical checks on an idle real card |
| `vfio-display` | KVM, the real card is the only display; OVMF runs its GOP driver | the physical checks on a primary real card, and the firmware framebuffer on it |

The VirtIO driver itself is covered by smoke steps 3, 5, 10 and 13 ([graphics.md](graphics.md#testing)): device
discovery, initialisation, BAR mapping, virtqueues with 16 commands in flight, GEM memory in scatter-gather runs,
framebuffer scanout, MSI-X interrupts, 2D transfers and flushes, virgl 3D submission, Venus.

## Real GPU through VFIO passthrough
**WSL2 cannot do this:** it has no IOMMU and no `vfio-pci` (Hyper-V gives WSL a paravirtual `/dev/dxg`, not the PCI
device). `tools/gpu/qemu_gpu.sh` and the suite detect WSL and say so. Passthrough needs Linux running on the PC itself
(a second disk, dual boot or a live USB with persistence).

### The owner's main PC: AMD Radeon RX 9070 (Navi 48, RDNA4)
Hardware: Ryzen 7 5700X (no integrated GPU), MSI B450 TOMAHAWK MAX, Radeon RX 9070 `1002:7550` (subsystem `1DA2:2490`).
With no second GPU this is **single-GPU passthrough**: the host loses its screen while the guest runs, so start it
over SSH from another device, or use `vfio-display` and watch OcarinaOs on the monitor.

1. **Firmware (BIOS):** SVM Mode on (OC → Advanced CPU Configuration), IOMMU **Enabled** (not Auto; under AMD CBS → NBIO
   Common Options), Above 4G Decoding on and Re-Size BAR on if the BIOS offers it (PCI Subsystem Settings), CSM off,
   Secure Boot off (Limine is not signed). Menu paths differ between BIOS versions.
2. **Slot:** the top x16 slot (CPU lanes). On this board it gets its own IOMMU group; the lower slot shares a group
   with the chipset devices (network, SATA) and would need the unsafe ACS override.
3. **Host Linux:** a kernel that drives RDNA4 (6.14 or newer), kernel command line `amd_iommu=on iommu=pt`. Check the
   groups with `tools/gpu/vfio_bind.sh --list`: the VGA function (`…:00.0`) and its HDMI/DP audio function (`…:00.1`)
   must be alone in their group(s), apart from PCIe bridges.
4. **Late binding:** do **not** bind the card to `vfio-pci` at boot (no `vfio-pci.ids=` on the command line). Navi 48
   has no FLR, only a bus reset, and a card claimed by `vfio-pci` before `amdgpu` initialised it is reported to stick in
   D3 and read back all ones. Boot with `amdgpu`, stop the display manager (`sudo systemctl stop display-manager`),
   then hand the functions over: `sudo tools/gpu/vfio_bind.sh 0000:0b:00.0 0000:0b:00.1` (use the addresses from
   `--list`).
5. **Run:** `sudo make test-gpu GPU_VFIO_DEVICES="0000:0b:00.0 0000:0b:00.1"` (idle card, std VGA console, results in
   the suite), or `sudo GPU_VFIO_DEVICES="0000:0b:00.0 0000:0b:00.1" tools/gpu/qemu_gpu.sh vfio-display > vfio.log`
   (the card drives the monitor; read `vfio.log` over SSH).
6. **Give the card back:** `sudo tools/gpu/vfio_bind.sh --restore 0000:0b:00.0 0000:0b:00.1`, then start the display
   manager. If the card does not come back (stuck in D3, all ones), reboot the host; `vfio-pci.disable_idle_d3=1` on
   the host command line helps on some systems.

The QEMU command line the `vfio` profile produces for these addresses:
```
qemu-system-x86_64 -machine q35 -accel kvm -cpu host -smp 4 -m 4G -bios /usr/share/ovmf/OVMF.fd \
  -cdrom ocarina-gpu-self-test.iso -fw_cfg name=opt/ovmf/X-PciMmio64Mb,string=65536 -vga std \
  -device pcie-root-port,id=vfio_port,chassis=2,slot=0 \
  -device vfio-pci,host=0000:0b:00.0,bus=vfio_port,addr=00.0,multifunction=on,rombar=0 \
  -device vfio-pci,host=0000:0b:00.1,bus=vfio_port,addr=00.1 -display none -serial stdio
```
- Both functions sit on one root port as on the host, so the guest sees one multifunction card.
- `X-PciMmio64Mb=65536` gives OVMF a 64 GiB window above 4 GiB: a 16 GiB Resizable BAR fits there, together with the
  other BARs. Without it OVMF cannot place the large BAR and the card has no aperture.
- `rombar=0` (idle profile): std VGA is the console, so the card's option ROM must not run. `vfio-display` keeps it
  (OVMF needs the GOP driver from it); `GPU_VFIO_ROMFILE=<dump>` supplies a dumped VBIOS if the ROM BAR reads badly.
- `-accel kvm -cpu host`: a real card's timeouts assume real CPU speed, so TCG is too slow.

Reports from other RX 9070 users (2025-2026): Proxmox VE and Unraid users saw "stuck in D3" with early binding and
display corruption after about 18 s on some hosts, and one Linux 7.0.1 host crashed in `vfio_pci_core_sriov_configure`
on bind. Expect to try more than one kernel version.

### The lab PC (backlog GPU-0)
i5-12400F without integrated graphics plus Radeon RX 6500 (Navi 24, RDNA2, `1002:743F`): the same steps with Intel
VT-d (`intel_iommu=on iommu=pt`) on a headless Debian host reached over SSH (`video=efifb:off`). Navi 24 has the RDNA2
reset quirks; `vendor-reset` may be needed between runs.

## Bare metal (the simplest real test)
Write `ocarina-gpu-self-test.iso` to a USB stick (Rufus in DD mode, or `dd`), boot it with Secure Boot off and pick
**OcarinaOs (recovery)** in the Limine menu (3 seconds). That entry also has `ocarina.self_test=gpu`; it prints the
kernel log on the screen, so the `GPU-TEST` lines appear there, and `dmesg | grep GPU-TEST` in the shell shows them
again. The card is the primary display in this setup, so only the read-only checks run on it. The disks are not
touched: the image runs from RAM.

The desktop on a real card: as long as only the firmware scanout exists, the compositor draws on `/dev/fb0`
(`[wayland] output WxH on /dev/fb0`). Once a native driver owns `/dev/dri/card0` and releases `/dev/fb0`, it must log
`[wayland] output WxH on /dev/dri/card0 (KMS)` and `[wayland] KMS: atomic commits, hardware cursor plane` (or
`legacy page flips`), then `[wayland] listening on wayland-0`. `KMS: commit failed`, `KMS: DIRTYFB failed` or
`cannot become DRM master` points at the driver's atomic, dirty-framebuffer or master handling ([compositor.md](../desktop/compositor.md#output)).
Plugging another monitor in must log a new `[wayland] output` line. On a laptop with two GPUs the compositor drives the
card whose connector has the display (the built-in panel first) and logs `[wayland] KMS: /dev/dri/cardN (<driver>)
drives the screen: eDP-1 connected`; that line must name the GPU wired to the panel. Our kernel registers only
`card0` today, so this needs the second GPU's DRM device first.

## Compatibility matrix
✅ verified on that hardware · 🧪 code ready, never run on that hardware · ❌ missing · ➖ does not apply.

| Area | VirtIO GPU (QEMU) | AMD Radeon (RDNA2-4) | NVIDIA GeForce (Turing+) | Intel Arc / Xe |
|------|-------------------|----------------------|--------------------------|----------------|
| PCI identification, device-ID table | ✅ | 🧪 RX 6400-9070 IDs | 🧪 RTX 4080/4090 IDs | 🧪 A750/A770/B580 IDs |
| Config space, BARs, MMIO read | ✅ | 🧪 | 🧪 | 🧪 |
| MSI/MSI-X programming | ✅ | 🧪 | 🧪 | 🧪 |
| VRAM aperture, Resizable BAR | ➖ (system RAM) | 🧪 | 🧪 | 🧪 |
| Firmware framebuffer display | ✅ | 🧪 (GOP) | 🧪 (GOP) | 🧪 (GOP) |
| Desktop on KMS (compositor: dumb buffers, page flips, cursor plane, hot-plug) | ✅ atomic | 🧪 needs `amdgpu` KMS | 🧪 needs `nouveau` or NVIDIA KMS | 🧪 needs `i915`/`xe` KMS |
| Function level reset | ✅ (idle device) | ❌ no FLR on Navi 48; vendor resets need `amdgpu` | ❌ needs the driver | ❌ needs the driver |
| Command submission | ✅ virgl, Venus | ❌ needs `amdgpu` (GPU-2) | ❌ needs NVIDIA open modules (GPU-4) | ❌ needs `i915`/`xe` (GPU-3) |
| 3D acceleration (OpenGL, Vulkan) | ✅ through the host | ❌ | ❌ | ❌ |
| VFIO passthrough tested | ➖ | ❌ not run yet (needs a Linux host) | ❌ no card | ❌ no card |

Rows turn ✅ only with a saved log from a run on that card (VFIO or bare metal).

## Limits
- The physical checks only read and program configuration space, BARs and the MSI tables; without a native driver a
  real card is never reset, given commands or asked for its VRAM size.
- The Linux driver layer keeps its own FLR (`pci_reset_function` in `kernel/driver_compatibility/linux/device/pci.c`): it sleeps
  with `msleep`, which drops the shim's kernel lock, while `pci_function_reset` sleeps in the native scheduler.
- No IOMMU driver (GAP-1): the IOMMU profiles show that DMA works with an IOMMU present, not that it is confined.
