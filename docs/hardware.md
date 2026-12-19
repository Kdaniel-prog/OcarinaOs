# Hardware support

Reviewed 2026-12-15. ✅ tested on the indicated path · ⚠️ implemented but awaiting physical tests · 🟡 partial support · ❌ missing.

QEMU tests cover the emulated devices and interfaces listed below. A successful virtual GPU test
does not establish native acceleration on the host's card. For physical devices, record the exact
model, PCI or USB ID, firmware and result in the [hardware checklist](hardware-test-checklist.md).

## Matrix
| Class | Device | Status | Notes |
|-------|--------|--------|-------|
| Platform | x86_64 GDT/TSS (per CPU), IDT, PIT | ✅ | the PIT only calibrates the TSC, HPET and LAPIC timer at boot; the 8259 PIC is masked |
| Platform | Local APIC, IOAPIC, LAPIC timer, MSI/MSI-X | ✅ | ISA IRQs go through the IOAPIC with MADT overrides; the LAPIC timer is one-shot (TSC-deadline mode when available), with no periodic tick on idle CPUs. Idle CPUs enter the ACPI `_CST` C-states (MWAIT, I/O or HLT) picked from the next timer event. Every PCI driver takes MSI-X, MSI or INTx through `pci_attach_interrupt` (`make test` step 11 checks the choice per device). See [drivers/platform.md](drivers/platform.md) |
| Platform | ACPI tables (MADT, FADT, MCFG, HPET), power off/reboot | ✅ | uACPI 7.0.0 AML interpreter: namespace loaded at boot, PCI INTx routed through `_PRT` and link devices (`make test` step 17). fixed and control-method power/sleep buttons as evdev keys (step 18), GPEs, embedded controller with `_Qxx` queries (needs a real laptop), `_SRS` for disabled links. Lid switch (`SW_LID`), batteries and AC adapters in `/sys/class/power_supply` with power-off at critical charge (step 18 test SSDT; real laptops in the HW round). `_CST` C-states (I/O C2 in step 18). CPU frequency through Intel HWP or AMD CPPC with the energy preference set by AC or battery (real hardware only; QEMU takes the `[CPUFREQ] no HWP/CPPC` path). Orderly power-off and restart: `reboot(2)`, sync, NVMe `CC.SHN`, `_PTS(5)` and S5 through uACPI, reset register then 8042 then EFI (steps 6 and 18) |
| Platform | SMP (multiple cores) | ✅ | threads run on every CPU: per-CPU EEVDF run queues, reschedule and TLB shootdown IPIs, affinity (q35 `-smp 4`, `make test` step 10). Kernel code is serialized by one kernel lock. See [scheduler.md](kernel/scheduler.md) |
| Platform | CPU frequency scaling, thermal zones, fans | 🟡 | schedutil on scheduler events (no governor timer) over `intel_cpufreq` (HWP), `amd-pstate` (CPPC MSRs), `cppc_cpufreq` (`_CPC`) or `acpi-cpufreq` (`_PSS`); ACPI thermal zones with critical power-off, passive cooling through cpufreq and fans; Linux `cpufreq/policy*` and `/sys/class/thermal`. QEMU tests `_PSS`, `_CPC`, the zones and the governor with test SSDTs (`make test` steps 4, 10, 18); HWP, AMD CPPC, PERF_CTL and the thermal interrupt need a bare-metal check ([drivers/platform.md](drivers/platform.md#cpu-frequency-and-thermal)) |
| Platform | HPET, CMOS RTC | ✅ | the HPET main counter is the clock source when the TSC is not invariant; the CMOS RTC sets `CLOCK_REALTIME` at boot. No RTC writes, alarms or HPET timers (comparators) yet |
| Bus | PCI configuration space | ✅ | shared driver `kernel/hal/bus/pci`: enumeration through bridges, BARs, capabilities, PCIe ECAM (MCFG) with port I/O fallback, MSI/MSI-X |
| Bus | virtio-pci (modern, virtio 1.x) | ✅ | shared transport `kernel/hal/bus/virtio` used by virtio-blk, virtio-net and virtio-snd; MSI-X or INTx |
| Display | Firmware framebuffer (Limine GOP/VBE) | ✅ | |
| Display | Bochs BGA (QEMU `-vga std`) | ✅ | |
| Display | VirtIO-GPU 2D (QEMU `-vga virtio`) | ✅ | modern + legacy transport, firmware framebuffer scanout. UEFI needs `virtio-vga`. Bare `virtio-gpu-pci` gives OVMF no framebuffer ([drivers/graphics.md](drivers/graphics.md)) |
| Display | DRM/KMS `/dev/dri/card0` + `renderD128` | ✅ | Linux DRM ABI: dumb buffers, SETCRTC, ADDFB/ADDFB2, PAGE_FLIP events, DIRTYFB, PRIME, virtgpu ioctls, atomic commits, primary, overlay and cursor planes; the compositor drives it through KMS |
| Display | VirtIO-GPU 3D: virgl (OpenGL) | ✅ | unmodified Mesa renders OpenGL ES through virgl (step 13); up to 16 commands in flight, completed by interrupt; fences still synchronous |
| Display | VirtIO-GPU 3D: Venus (Vulkan) | ✅ | Mesa's Venus ICD renders and reads back a Vulkan triangle in step 13; host needs QEMU 9.2+ with `venus=true` and virglrenderer 1.0+ built with Venus and its render server (`virgl_render_server`) |
| Display | Firmware DRM/KMS | ✅ | QEMU standard VGA, fixed XRGB8888 boot mode, dumb buffers, dirty rectangles, page flips and console restore. No render node. |
| Display | Mesa software rendering | ✅ | Optional live graphics ISO, llvmpipe GLES and Lavapipe Vulkan. Run `make test-graphics`. |
| Display | AMD Radeon, NVIDIA GeForce, Intel graphics | ❌ | Native accelerated drivers are missing. The firmware framebuffer can still display pixels. The GPU test profiles identify the card and check its configuration space, BARs, MMIO and MSI-X, but have not run on a real card yet ([drivers/gpu-testing.md](drivers/gpu-testing.md#compatibility-matrix)). See "GPU drivers" below. |
| Network | Network interface layer (`kernel/net/core/network_interface`) | ✅ | drivers register send/poll/link callbacks; the stack binds to the first interface with link. Details: [drivers/network.md](drivers/network.md) |
| Network | Intel e1000 (8254x, QEMU default) | ✅ | DHCP lease verified in tests |
| Network | Intel e1000e (82574L, QEMU `e1000e`) | ✅ | ARP round trip verified in tests |
| Network | virtio-net (modern virtio-pci) | ✅ | ARP round trip verified in tests |
| Network | Realtek RTL8139 | ✅ | ARP round trip verified in tests |
| Network | Intel I217/I218/I219 (e1000e, PCH) | ⚠️ | PHY, ULP exit and LANPHYPC implemented, physical verification pending, see [drivers/network.md](drivers/network.md) |
| Network | Realtek RTL8111/8168/8125 (r8169 family) | ⚠️ | written to the Linux r8169 layout, untested (QEMU can't emulate it) |
| Network | Intel I225/I226 (igc) | ⚠️ | written to the Linux igc layout, untested (QEMU can't emulate it) |
| Network | Wi-Fi (Intel AX2xx etc.) | 🟡 | default kernel: detection only. Linux-compat ISO: upstream cfg80211 + mac80211 run, `mac80211_hwsim` radios register, `hostapd` and `wpa_supplicant` associate them with WPA2-PSK (CCMP) and WPA3-SAE (GCMP), DHCP and ping cross the link, `regulatory.db` loads (smoke step 14); Realtek `rtw88` (RTL8822CE) and `rtw89` (RTL8852AE) are linked and register their PCI drivers (untested on real cards); Intel `iwlwifi` and MediaTek `mt76` (MT7921E) are linked and register their PCI drivers (linked, untested on real hardware: QEMU has no such device) (H7, [plan](drivers/linux-driver-compatibility.md#stage-3-wi-fi)) |
| Network | Bluetooth | 🟡 | Linux-compat ISO: upstream `net/bluetooth` (HCI, mgmt, L2CAP, SMP, RFCOMM, SCO, HIDP) and `hci_vhci`; BlueZ pairs two virtual controllers with consent, moves L2CAP, RFCOMM and HID data and HID keys reach `/dev/input` (step 30). No USB adapter yet: `btusb`/`btintel`/`btrtl` need the shim's USB core, and QEMU has no Bluetooth device. See [drivers/bluetooth.md](drivers/bluetooth.md) |
| Storage | ATA PIO | ✅ | legacy primary IDE channel, 28-bit LBA; checked by hand with an IDE disk, not in `make test` ([drivers/storage.md](drivers/storage.md)) |
| Storage | Block device layer (`kernel/block`) | ✅ | registry of reference-counted devices, bounce-buffered sector I/O under a sleeping lock, boot self-test of sector 0; hot-unplug of a mounted disk fails old mounts and descriptors with `EIO` and never lets them reach the next disk in the slot (QEMU USB disk, `make test` step 27; real USB stick: [checklist](hardware-test-checklist.md#mounted-disk-removal-h24)) |
| Storage | AHCI (SATA) | ✅ | HBA reset, READ/WRITE DMA EXT, interrupt-driven. No ATAPI, no NCQ |
| Storage | NVMe | ✅ | admin queues + one I/O queue pair, PRP lists, interrupt-driven; a timed-out command resets the controller and is retried (`make test` step 17). **The norm on real PCs** |
| Storage | virtio-blk | ✅ | modern virtio-pci transport, one interrupt-driven queue |
| Input | Intel LPSS / DesignWare I2C | 🟡 | [HID descriptor diagnostic](drivers/i2c.md) and host transfer checks. Physical hardware and input reports pending. |
| Input | PS/2 keyboard + mouse | ✅ | |
| Input | USB HID boot keyboard + mouse | ✅ | verified in tests (`usb-kbd`, `usb-mouse`); feeds the PS/2 input path and `/dev/input/event*`. No autorepeat or LEDs yet |
| Input | USB gamepads, joysticks, tablets, other report-protocol HID | ✅ | HID report descriptor parser, one `/dev/input/eventN` per device with EV_ABS absinfo; `usb-tablet` in `make test` step 11, joystick mapping by a boot self-test. Xbox pads (xpad) are INP-2. See [drivers/input.md](drivers/input.md) |
| USB | xHCI host controller, hubs, hotplug | ✅ | interrupt-driven (MSI-X, 1 ms moderation). Hot-unplug in `make test` step 11; hubs verified by hand. See [drivers/usb.md](drivers/usb.md) |
| USB | Mass storage (Bulk-Only + SCSI) | ✅ | QEMU tested a 3 TiB disk with READ/WRITE(10/16), late device nodes and hot-unplug (`tools/test/hardware/usb_large_disk.sh`). Bulk-Only reset recovery in step 17. One LUN, no UAS. |
| Audio | Intel HDA | ✅ | every controller and codec (one card per codec, analog cards before HDMI-only ones), CORB/RIRB, widget graph walk, BDL playback + capture DMA, period interrupts over MSI or INTx, mixer controls. ALSA `/dev/snd` (controlC<n>, pcmC<n>D0p/c, timer); two controllers play in `make test` step 17. HDMI audio setup (ELD, infoframes) is missing ([drivers/audio.md](drivers/audio.md)) |
| Audio | virtio-snd | ✅ | PCM playback + capture through the same ALSA nodes, MSI-X; `make test` step 11 ([drivers/audio.md](drivers/audio.md)) |
| Audio | Analog microphone on an HDA codec | 🟡 | QEMU checks capture DMA position on silence. Verify input routing, signal and gain on a real codec. Jack routing implemented, physical validation pending. |
| Audio | USB microphones, headsets and DACs | 🟡 | USB Audio Class 1 and 2 playback and capture, feedback, mixer, hot-unplug; checked in QEMU (`usb-audio`, usbredir test devices), not yet on a real headset or DAC ([drivers/audio.md](drivers/audio.md#usb-audio-usb-ticket-h05)). |
| Video | USB webcams | 🟡 | USB Video Class 1.0-1.5 (YUYV, UYVY, NV12, MJPEG; isochronous and bulk) on V4L2 `/dev/video*` with MMAP buffers, dma-buf export and processing-unit controls, checked in QEMU with usbredir test cameras (smoke step 32); real cameras are untested ([drivers/camera.md](drivers/camera.md)). |
| Printing | USB and network printers | ❌ | USB printer class, IPP-over-USB and userspace printing through CUPS are pending (PERIPH-1). |

## Priority order for real hardware
1. Verify PCI/PCIe, APIC/IOAPIC, MSI-X, ACPI and multicore scheduling on the target machine.
2. xHCI + USB HID, so keyboard and mouse work on modern PCs.
3. NVMe + AHCI, so the system can install to a real disk.
4. RTL8111/8125 + Intel I219/I225, which cover most onboard Ethernet: drivers written, verify them on real hardware.
5. HDA codec + DMA for audio.
6. GPU (below). After that, Wi-Fi.

## GPU drivers (AMD, NVIDIA, Intel)
These are the largest drivers in any OS. Linux's amdgpu alone is several million lines, mostly generated register
headers, and it needs vendor firmware blobs. Writing them from scratch is not realistic.
The proven approach is **FreeBSD's LinuxKPI**: a layer that implements the Linux kernel's internal APIs (DRM, DMA, PCI,
workqueues, …). FreeBSD runs Linux's amdgpu and i915 drivers through this layer almost unmodified.
OcarinaOs follows the same plan (phase H7; stage 1 works: the shim runs Linux's virtio-pci + virtio-rng unmodified, see
[drivers/linux-driver-compatibility.md](drivers/linux-driver-compatibility.md)). Wi-Fi drivers (Intel `iwlwifi`, Realtek `rtw88/rtw89`, MediaTek `mt76`) go through the same layer, as on FreeBSD:

| Vendor | Kernel driver (through the shim) | Userspace (Vulkan / OpenGL) |
|--------|----------------------------------|-----------------------------|
| AMD | Linux `amdgpu` + AMD firmware | Mesa RADV / radeonsi |
| Intel | Linux `i915` / `xe` | Mesa ANV / iris |
| NVIDIA | NVIDIA open kernel modules (Turing and newer) | Mesa NVK, or NVIDIA's proprietary userspace |

### Plan for real GPUs (owner, 2026-12-13)
No GPU driver means no games on real PCs: the biggest risk of the project. It is removed step by step
(tickets GPU-0..GPU-5 in [backlog.md](backlog.md#kernel-distributions-and-real-gpus-owner-2026-12-13)):
1. **Firmware fallback (GPU-5).** The desktop uses the boot framebuffer. The optional live image includes
   software GLES and Vulkan for applications. Offscreen triangle readback is verified. DXVK remains unverified.
2. **Hardware lab first (GPU-0):** WSL2 cannot pass a GPU through. A Linux PC with an IOMMU and a cheap AMD card boots
   OcarinaOs in QEMU with VFIO passthrough, so real-GPU tests run automatically; bare-metal USB boots log over the network.
   The test ISO, QEMU profiles and passthrough steps (including the RX 9070) are in [drivers/gpu-testing.md](drivers/gpu-testing.md).
3. **Upstream DRM core in the shim, tested in QEMU (GPU-1):** run Linux's DRM core, TTM, dma-buf, dma-fence and
   drm_sched, plus Linux's own `virtio_gpu` driver, through the compatibility layer. This proves the whole DRM surface
   without real hardware; then each GPU driver only adds its own APIs. One DRM implementation remains afterwards.
4. **AMD first (GPU-2):** `amdgpu` is open, FreeBSD's drm-kmod already runs it through LinuxKPI, Mesa RADV is the best
   Vulkan driver for Proton, and most handhelds use AMD. Firmware from linux-firmware (redistributable).
5. **Intel next (GPU-3):** `i915`/`xe` for laptops, tested on a bare-metal laptop.
6. **NVIDIA (GPU-4):** the NVIDIA open kernel modules (Turing and newer, MIT/GPL); userspace either NVIDIA's own
   (a plain Linux program on our ABI) or Mesa NVK.

VirtIO-GPU can use either a physical GPU or software rendering on the host.
