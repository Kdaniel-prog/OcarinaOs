# Roadmap — Windows + Linux games, Windows 11-style desktop

## Where we are (2026-12-12)
- Boots via Limine (BIOS/UEFI). PMM/VMM/heap, scheduler, VFS (ramfs/devfs/procfs, ext4 read-write with journal, FAT16/32 and exFAT read-write, NTFS read-only, GPT/MBR partitions: [filesystems.md](kernel/filesystems.md)), Ethernet + TCP/IP.
- Personalities: Linux ELF (~190 syscalls: threads, futex, fork/exec, signals, epoll, mmap; static glibc programs and busybox run: [linux-abi.md](kernel/linux-abi.md)), Windows PE64 (a few NT calls), Mach-O (test only).
- Desktop: userspace compositor over `/dev/fb0` + AF_UNIX + `/dev/shm`. OOBE setup wizard runs as a client.
- Network: interface layer + e1000, e1000e, virtio-net, RTL8139 verified in QEMU (DHCP lease, ARP round trips); RTL8111/8168/8125 and I225/I226 written but untested. Shared PCI driver enumerates all functions.
- Storage: block layer with AHCI, NVMe, virtio-blk, USB mass storage and ATA PIO drivers; disks with ext4 or FAT32 mount at `/mnt/<disk>`. Audio: ALSA `/dev/snd` on Intel HDA and virtio-snd. Input: PS/2, USB boot keyboards and mice, report-protocol HID (gamepads, tablets) as evdev nodes. Every PCI driver is interrupt-driven. Full hardware matrix: [hardware.md](hardware.md).
- Graphics: BGA / VirtIO-GPU 2D, DRM/KMS on `/dev/dri/card0`, virgl 3D commands verified in QEMU (no Mesa yet). See [drivers/graphics.md](drivers/graphics.md).

## Strategy: games
Games need a huge amount of API surface: Win32, DirectX 9–12, Vulkan/OpenGL, audio, input, threads, a filesystem.
Rewriting that natively would take decades. The realistic path is the one Steam Deck uses:

```
Windows game (.exe) → Wine/Proton (Win32 in userspace) → DXVK/VKD3D (DirectX → Vulkan) ─┐
Linux game (ELF)    → glibc, SDL2, Vulkan/OpenGL loader ───────────────────────────────┤
                                                                                       ▼
                                                    Mesa (userspace GPU driver)
                                                                                       ▼
                         OcarinaOs Linux ABI: syscalls, /dev/dri DRM ioctls, evdev, ALSA, futex, epoll
```

So the **Linux personality is the foundation for both game types**. Every Linux syscall we add correctly unlocks
existing userspace software (Wine, Mesa, SDL) with no porting.
The native NT personality stays for small native Windows tools. It is not the path for games.

Limits to be honest about:
- Kernel-level anti-cheat games (Valorant, many competitive shooters) will not run. They don't run on Linux either.
- Real-hardware 3D needs a native GPU driver (amdgpu/i915-class work: very large). The first 3D target is QEMU
  VirtIO-GPU with Venus (Vulkan) / virgl, so games use the host GPU.

## Phases
**Rule (owner, 2026-12-16, replaces the 2026-12-12 hardware-first rule): UI work runs in parallel with H1–H7.** Order: a new Wayland compositor and the setup wizard (U1), then the desktop shell; both drawn like the mockups in `docs/design/`.

| # | Phase | Key work | Unlocks |
|---|-------|----------|---------|
| G0 | Hygiene | CLAUDE.md, docs/, skills, `.gitignore`, dead code removed, `make test`, shared PCI driver (`kernel/hal/bus/pci`) + port I/O (`kernel/hal/cpu/port_io.h`); warnings at 0; remaining: abbreviated names | Clean base |
| H1 | Platform | ACPI (RSDP, MADT, FADT, MCFG, HPET), Local APIC + IOAPIC instead of the 8259 PIC, LAPIC timer, MSI/MSI-X, PCIe ECAM, SMP (threads on all cores, [scheduler.md](kernel/scheduler.md)), spinlocks, wait queues, `hlt` idle, tickless timers ([drivers/platform.md](drivers/platform.md)) | Multicore, modern interrupts, low idle CPU |
| H2 | USB + Bluetooth | xHCI, USB core (enumeration, hubs), HID keyboard/mouse/gamepad, USB mass storage; Bluetooth is Linux `net/bluetooth` through the shim since H34–H37 ([drivers/bluetooth.md](drivers/bluetooth.md)) | Input on modern PCs |
| H3 | Storage + audio | Block layer, AHCI, NVMe, virtio-blk; Intel HDA codec + DMA playback/recording | Real disks, sound |
| H4 | Ethernet | One network-interface layer; virtio-net, RTL8139, e1000e (Intel 82574/I219), RTL8111/8168/8125, Intel I225/I226 | Internet on real PCs |
| H5 | Linux ABI + filesystems | threads, futex, signals, epoll, eventfd, memfd, `SCM_RIGHTS`, full mmap; ext4, FAT32/exFAT, NTFS read. Done: the ABI part, ext4 read-write with journal, FAT16/32 and exFAT read-write, NTFS read, GPT/MBR partitions, flush/fsync, file locks ([linux-abi.md](kernel/linux-abi.md), [filesystems.md](kernel/filesystems.md)); remaining: the H5-3 ABI gaps | Unmodified Linux programs (needed by Mesa) |
| H6 | 3D in QEMU | DRM/KMS ioctls, VirtIO-GPU 3D (virgl/Venus), Mesa. Done: DRM/KMS on `/dev/dri`, virgl commands, Mesa OpenGL ES through virgl, blob resources, host-visible memory, `/sys` GPU discovery ([drivers/graphics.md](drivers/graphics.md)), Vulkan through Venus (step 13) | 3D using the host GPU |
| H7 | Linux driver compatibility layer | LinuxKPI-style shim (like FreeBSD): AMD `amdgpu`, Intel `i915`/`xe`, NVIDIA open kernel modules; Wi-Fi `iwlwifi` (Intel), `rtw88/rtw89` (Realtek), `mt76` (MediaTek) through the same shim. Stage 1 done: shim + unmodified Linux virtio-rng proof; stage 3 partly: Linux 6.18 cfg80211 + mac80211 + `mac80211_hwsim` radios run on the shim, userspace netlink still missing ([plan](drivers/linux-driver-compatibility.md)) | Real GPUs and Wi-Fi |
| U1 | Desktop shell | Userspace Wayland compositor, Rust UI toolkit, taskbar, Start, File Explorer, Settings (`docs/desktop/ui-design.md`) | Beautiful usable desktop |
| U2 | Apps | Package manager (.deb), Store, first-boot essentials, Google Chrome | Web, apps |
| U3 | Linux games | Steam, Vulkan through Mesa, ALSA/PipeWire | Linux games |
| U4 | Windows apps and games | Ocarina Game Layer: Wine + DXVK + VKD3D-Proton. Stage 1 done (WINE-1): unmodified Ubuntu Wine 9 runs a console `hello.exe` (smoke step 22). **Web install flow (owner, 2026-12-12; Windows is the preferred path):** click Download on a vendor site in Chrome → `setup.exe`/`.msi` lands in Downloads with a toast "Windows app detected → Run" → the vendor installer runs as on Windows (NSIS, Inno Setup, InstallShield, MSI) → its shortcuts become Start menu and desktop entries with the real app icon → the app is listed in Settings → Apps with a working Uninstall. Linux: `.deb` opens in the package manager, AppImage and Flatpak run after one confirmation. Smoke test installs a CC0/open-source Windows installer (e.g. 7-Zip, Notepad++) unattended and checks the Start menu entry | Windows apps and games installed from the web like on Windows |
| U5 | Trust | Secure Boot, TPM measured boot, attestation API for anti-cheat vendors | Vendor anti-cheat support possible |
| U6 | Everyday desktop features | Notifications (USB plugged in, app blocked as malware, …), taskbar search, Task Manager, Settings → Display (resolution, scale, multi-monitor duplicate / extend / second screen only), a setup wizard redesigned from scratch (`docs/desktop/ui-design.md` → Setup wizard; the current one is deleted when it lands), Recycle Bin with a full/empty icon on the taskbar, restore points on disk, shared folders on the network (DESK-1..DESK-3 in [backlog.md](backlog.md)) | Windows-level ease of use |
| U7 | Permissions + malware protection | macOS-style prompts for camera, microphone, files, screen recording, network, …; one Privacy panel that lists every app and what it was allowed, with **per-app settings like macOS** (each app its own Allow / Ask / Never per permission, per-permission and per-app pages); built-in malware protection that blocks on behaviour (ransomware-style mass encryption, credential theft, injection) with a plain-language explanation and a user override. **Privacy alerts (owner, 2026-12-13):** any app, anti-cheat clients included, that tries to collect something it was not allowed to (a screenshot or screen recording, input, files, passwords, contacts, location) is blocked and the user gets a notification saying which app tried what, where it can also be allowed; consent is mandatory: protected resources are denied until the user says yes, and apps can only do what they were granted; allowed use shows a live indicator (PRIV-1 in [backlog.md](backlog.md)). Design: [security/permissions.md](security/permissions.md), tickets PERM-1..9. No blanket exemptions, and no flagging by file name or "cracked" label alone | Safe by default without false alarms |
| U8 | Editions | Server edition (no desktop, SSH, containers, the Linux-like footprint), tablet edition (touch shell, on-screen keyboard), phone edition (ARM64 port, modem, power management). All share one kernel and one package base | OcarinaOs beyond the desktop |
| U9 | Business edition (owner, 2026-12-12) | **Optional**: setup asks "personal or work use"; personal use is free and has none of this; the Business edition is paid but cheap. It adds: several users per PC with roles; only administrators install or remove apps (Windows installers and Linux packages alike); custom roles; audit log; disk encryption; MFA sign-in; joining a company directory (Active Directory, LDAP) and central policies; features that support the NIS2 Article 21 measures. Tickets ENT-1..ENT-9 in [backlog.md](backlog.md) | Usable in companies like Windows Pro/Enterprise |

**Not only games (owner, 2026-12-12):** OcarinaOs must also work for everyday work and learning: office suites, browsers,
IDEs and compilers, video calls. These come through the same Linux and Windows ABIs; nobody has to write
OcarinaOs-specific apps or games. U6–U8 start only after the hardware phases and U1 work.

**Goal (owner, 2026-12-12): every row of `docs/hardware.md` reaches ✅.**
Work waves (each wave starts when what it depends on is merged and `make test` is green):
1. **Wave 1 (done):** H1 platform, H2 USB + Bluetooth, H3 storage + HD Audio, H4 Ethernet.
2. **Wave 2 (done, except Mesa and the remaining filesystems):**
   - H6 3D in QEMU: VirtIO-GPU 3D commands, DRM/KMS ioctls on `/dev/dri/card0`.
   - H5 Linux ABI + filesystems: needed before Mesa and firmware files can load from disk.
3. **Wave 3 (stage 1 done):** H7 Linux driver compatibility layer (needs SMP, MSI, wait queues, DMA API and firmware loading from H1/H5),
   then `amdgpu`, `i915`/`xe`, the NVIDIA open modules and the Wi-Fi drivers on top of it.

QEMU can't test RTL8111/8125, Intel I219/I225, real Wi-Fi or real GPUs. Those drivers are written to the datasheets
or Linux sources and verified on real hardware. See [hardware.md](hardware.md).

## Priority (owner, 2026-12-13)
**First goal: OcarinaOs Desktop that runs games.** Kernel features the Server edition needs are built at the same time
when they are kernel work (most are shared with gaming: namespaces and cgroup v2 for Steam's pressure-vessel and for
containers, netlink, the NVIDIA open modules for CUDA). Testing targets OcarinaOs Desktop; the Server edition gets only a
headless boot check until its own phase. Order:
1. Finish the REV review tickets (freeze).
2. Gaming-critical kernel ABI: COMPAT-4 (`futex_waitv`, `/dev/ntsync`) ✅, SEC-12 namespaces, cgroup v2 (core with the cpu
   and pids controllers ✅; CGROUP-1 and CGROUP-2 open), NET-5 netlink, MEM-1..MEM-7.
3. The other kernel work: backlog wave E rows E1–E3 (users and processes, device discovery, ACPI and laptops) and GAP-1..GAP-8.
4. INST-1 installer with a persistent root on disk (UEFI install and boot from disk done, [installer.md](desktop/installer.md); BIOS, swap, dual boot and the UI page remain).
5. Real GPUs last (owner, 2026-12-13): GPU-5 fallback, GPU-0 lab, GPU-1 upstream DRM core, GPU-2 `amdgpu`, then GPU-3 and GPU-4.
6. UI phases, started 2026-12-16 next to the hardware work: U1 Wayland compositor, setup wizard and shell, U2 apps, U3 Steam and Linux games, U4 Windows games.

## Kernel and distributions (owner, 2026-12-13)
See [architecture.md](architecture.md#kernel-and-distributions-owner-2026-12-13). Steps, after the review freeze:
- **D1: OcarinaOs Desktop on the Linux kernel too.** A test boots the same desktop userspace on a stock Linux kernel in
  QEMU. This is the fallback that gives games on real GPUs before Ocarina's own GPU drivers are ready.
- **D2: Distribution milestone.** An unmodified Debian userspace with systemd boots on the Ocarina kernel (needs cgroup v2,
  namespaces, netlink, udev uevents, complete `/sys` and `/proc`).
- **D3: Game edition (optional).** gamescope + Steam Big Picture session, SteamOS-style, on either kernel.
- **REPO-1:** top-level folder split into kernel and distributions ([backlog.md](backlog.md#kernel-distributions-and-real-gpus-owner-2026-12-13)).
- **Real GPUs:** the plan in [hardware.md](hardware.md#plan-for-real-gpus-owner-2026-12-13).

## Resource targets (match Linux-class footprint)
- Idle desktop: under 150 MB RAM, about 0% CPU (the compositor redraws only damaged regions and only on events).
- Kernel image under 2 MB. No kernel thread wakes up periodically without a reason.
- Shared libraries mapped once and shared between processes. Page cache memory can be reclaimed.
