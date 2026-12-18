# OcarinaOs architecture

OcarinaOs is its **own operating system with its own kernel**. It is not a Linux distribution.
It runs Linux and Windows software by **speaking their interfaces (ABIs)**, the way WSL1 ran Linux programs on the NT
kernel and FreeBSD's Linuxulator runs them on the FreeBSD kernel.
Guiding principle: **implement interfaces exactly, then reuse existing software unmodified.**
Every correct Linux syscall or Wayland message unlocks thousands of existing programs with zero porting.

```
┌───────────────────────────────────────────── User space ─────────────────────────────────────────────┐
│  Ocarina Shell (Windows 11-style desktop): taskbar · Start · File Explorer · Settings · Store · Task Mgr │
│  Ocarina UI toolkit (own widgets + design system, see ui-design.md)                                   │
│                                                                                                       │
│  Linux apps & games          Windows apps & games              Native Windows tools                   │
│  (Chrome, Steam, SDL games)  (.exe → Ocarina Game Layer:       (small PE64 programs,                  │
│        │                      Wine + DXVK + VKD3D-Proton)       NT personality)                       │
│        ▼                              ▼                                │                              │
│  Linux runtime: unmodified glibc + Debian-compatible libraries in /usr │                              │
│  Mesa (Vulkan/OpenGL) · PipeWire/ALSA libs · fontconfig · OpenSSL     │                              │
│                                                                        │                              │
│  Ocarina Compositor: real Wayland protocol server (xdg-shell, wl_shm, linux-dmabuf, wl_seat)          │
│  Ocarina Package Manager: .deb packages (Debian repos) + first-boot essentials (Chrome, Steam)        │
└────────────────────────────────┬───────────────────────────────────────┬──────────────────────────────┘
                     Linux syscall ABI (primary)                NT syscall ABI      Mach/BSD ABI (low priority)
┌────────────────────────────────┴───────────────── Kernel ──────────────┴──────────────────────────────┐
│  Compatibility: linux/ (ELF, syscalls, signals, /proc, /sys)   windows/ (PE, NT calls)   macos/       │
│  Core: scheduler (SMP, wait queues) · memory (demand paging, page cache, shared libs) · VFS           │
│        (ext4, FAT32/exFAT, NTFS read, ramfs, devfs, procfs, sysfs) · IPC (AF_UNIX, pipes, shm, futex) │
│  Network: virtio-net/e1000 → Ethernet/ARP → IPv4/IPv6 → TCP/UDP → DHCP/DNS → Linux socket ABI         │
│  Device interfaces (Linux-compatible): /dev/dri/card0 (DRM/KMS) · /dev/input/event* · /dev/snd/*      │
├───────────────────────────────────────── HAL ────────────────────────────────────────────────────────┤
│  x86_64 (GDT/IDT/APIC/SMP) · VirtIO (gpu 3D, net, blk, snd) · AHCI/NVMe · xHCI/USB HID · PCI · ACPI   │
│  Later: Linux GPU driver compatibility shim (like FreeBSD LinuxKPI) for real AMD/Intel GPUs           │
└──────────────────────────────────────────────────────────────────────────────────────────────────────┘
```

## Kernel and distributions (owner, 2026-12-13)
Like Linux, the kernel and the systems built on it are separate products:

| Name | What | Contents |
|------|------|----------|
| **Ocarina** | The kernel | `kernel/`, `kernel/hal/`, the Linux driver compatibility layer, the Linux/NT/Mach ABIs |
| **OcarinaOs Desktop** | First distribution (`distribution/`) | Wayland compositor, Windows 11-style shell, setup wizard, Game Layer, package manager |
| **OcarinaOs Server** | Headless distribution for AI and other servers | No compositor; SSH, containers (namespaces, cgroup v2), GPU compute (CUDA through the NVIDIA open modules, ROCm through `amdgpu`), remote management (ENT) |
| Later | Tablet, phone, game edition | Game edition: a gamescope session with Steam Big Picture, like SteamOS's Game Mode |

Rules:
- **A distribution uses only the Linux ABI.** Ocarina-only interfaces (for example `/proc/memory_tags`) are optional
  extras with a fallback. So **OcarinaOs Desktop and Server also run on the Linux kernel**. That lets them ship on real
  hardware early, with Linux's GPU and Wi-Fi drivers, and switch to the Ocarina kernel once it passes the hardware tests.
- **Anyone may build a distribution on Ocarina** (GPL-2.0). Milestone proving the ABI is complete: an unmodified Debian
  userspace with systemd boots on the Ocarina kernel ([roadmap.md](roadmap.md#kernel-and-distributions-owner-2026-12-13)).
- Keep the kernel and distribution in separate source trees. Host tools, tests, documentation
  and external dependencies stay at the repository root. Generated ISO paths are unchanged.

### Compatibility boundaries

| Responsibility | Location | Execution model |
|---|---|---|
| CPU entry and hardware interfaces | `kernel/arch/x86_64/`, `kernel/hal/` | Architecture-specific assembly, CPU support, buses and platform firmware. |
| Device drivers | `kernel/drivers/` | GPU, audio, input, storage, network, wireless and USB devices. |
| Device lifecycle and power | `kernel/device/`, `kernel/power/` | Driver registration, suspend tests, shutdown and restart. |
| Imported Linux drivers | `kernel/driver_compatibility/linux/` | The driver bridge adapts Linux kernel interfaces. |
| Linux apps | `kernel/compatibility/linux/` | ELF loading and system calls use the shared scheduler, virtual memory, IPC and VFS. |
| Windows apps | `distribution/userspace/` | Wine runs on the Linux ABI. Proton and the graphics stack belong here. The native PE tests in `kernel/compatibility/windows/` exercise a small NT subset. |
| macOS apps, later | `kernel/compatibility/macos/` | Keep Mach-O and Darwin experiments isolated. Evaluate Darling in userspace after Linux and Windows. |
| Desktop and app policy | `distribution/desktop/`, `distribution/services/`, `distribution/applications/` | The compositor, shell, store and settings communicate through userspace services. The kernel enforces resource access. |

The default image runs the compositor and setup wizard. Wine currently comes from the test disk.
The store, per-app permission prompts, Proton and Darling are planned components.


## Layer rules (where code goes)
| Rule | Why |
|------|-----|
| The kernel does no drawing and has no GUI. It exposes devices only. | Crash isolation and low kernel footprint |
| GUI, shell and apps are userspace processes. | Same as every modern OS |
| The compositor speaks the **real Wayland protocol**. It is a userspace program on upstream libwayland-server (`distribution/desktop/wayland_compositor/`); the old private-protocol compositor, its setup and the in-kernel Wayland server were deleted on 2026-12-17 ([compositor.md](compositor.md)). | Chrome (Ozone/Wayland), Firefox, GTK, Qt, SDL2 and Wine's `winewayland.drv` all work with no porting |
| Device interfaces copy Linux (DRM ioctls, evdev structs, ALSA). | Mesa, libinput and SDL run unmodified |
| Networking is in the kernel up to sockets. TLS and HTTP live in userspace libraries. | Same split as Linux. Browsers bring their own TLS |
| Windows games go through Wine/Proton on the Linux ABI, not through a native Win32 rewrite. | ReactOS shows that a native rewrite takes decades |
| Bundle only freely redistributable software. Chrome and Steam are **downloaded from their vendors** on first boot by the package manager. | Licensing |

## Key subsystems
### Kernel protection from user programs
Kernel code never dereferences a user pointer: every personality copies user memory through `copy_from_user`,
`copy_to_user` and friends (`kernel/mm/user_memory.h`), which turn faults into `-EFAULT` through an exception table.
SMEP, SMAP and UMIP are on wherever the CPU has them, and every return to user mode checks the register state (in all
personalities: Linux raises SIGSEGV, NT and Mach end the process).
Kernel page tables are W^X with no user bit, user address spaces are randomized per exec, and kernel stacks have guard
pages, IST stacks for #DF/NMI/#MC and a stack-protector canary seeded from the ChaCha20 random generator.
Details and rules for new syscalls: [kernel-hardening.md](kernel-hardening.md).

### Scheduling, SMP and kernel locking
Threads run on every CPU (per-CPU EEVDF run queues, idle stealing, reschedule and TLB shootdown IPIs). There is no
periodic tick: each CPU's LAPIC timer is one-shot and programmed for the next timer event or slice end. Kernel code
runs under one sleeping kernel lock, dropped on every return to user mode; interrupt handlers use spinlocks only.
**Lock order** (outer to inner): kernel lock → driver/subsystem spinlocks (futex buckets: pairs by address) → wait queue
lock → run queue locks (pairs by address) → timer queue lock → leaf locks. A dead thread is freed only after the CPU
that ran it has switched away (the reaper frees it; the address space goes with the last thread of a process).
Details, complexity and limits: [scheduler.md](scheduler.md).

### Files: inodes, dentries, open files
The VFS copies Linux's object model: a reference-counted inode (`vnode_t`) per file, a dentry per name (the dentry
cache, with negative entries), and an open file description (`open_file_t`) shared by `dup` and `fork`. Every
personality (Linux, NT, Mach) and every filesystem goes through these objects, so unlink-while-open, rename,
per-open driver state (DRM, ALSA, evdev) and file locks behave the same everywhere. Details:
[filesystems.md](filesystems.md#vfs).

### Devices: driver model, /sys and uevents (decision, 2026-12-14)
Drivers bind to devices through one Linux-style driver model (bus, device, driver, class; probe/remove, hot-plug,
suspend/resume): [drivers/driver-model.md](drivers/driver-model.md). The kernel exports it the way Linux does: the same
`/sys` layout, the same device numbers and the same `NETLINK_KOBJECT_UEVENT` messages. **Decision: device discovery in
userspace runs an unmodified `systemd-udevd`** (with its stock rules, `hwdb` and builtins) instead of a home-grown
device manager, so libudev, libinput, Mesa, PipeWire, SDL and Steam find devices with no patches. The kernel keeps no
device-naming policy: it only makes the kernel side byte-compatible.

### Ocarina Game Layer (our "Proton")
Wine runs Windows programs natively. It is not an emulator and not a virtual machine: it translates Win32 calls into
POSIX/Linux calls. Valve's Proton = Wine + DXVK (D3D9/10/11 → Vulkan) + VKD3D-Proton (D3D12 → Vulkan).
OcarinaOs ships the same stack as a system component. Double-clicking an `.exe` starts it in a per-app Wine prefix.
Once Steam for Linux runs, Steam brings its own Proton for Steam games automatically.

**ReactOS (checked 2026-12-12):** its user-mode DLLs are almost all Wine code, so it does not run Windows programs
better than Wine. What it does give us:
- its own `ntdll`, `kernel32`, `user32`, `gdi32` and NT kernel. These are GPL-2.0, the same as our kernel, so they are
  a legal reference, and a code source with credit, for the small native NT personality (`kernel/compatibility/windows/`);
- its API tests (`modules/rostests`), which document undocumented NT behaviour.

It does not change the plan: Windows apps go through the Game Layer, and Windows kernel drivers are not a goal
(Linux drivers come through the shim). The native NT personality (and the low-priority Mach one) stays small and is
only kept safe: per-process handle tables of `open_file_t`, unknown services fail, user pointers go through the copy
helpers, and every personality shares one process teardown ([kernel-hardening.md](kernel-hardening.md#nt-and-mach-personalities-sec-4)).

### Networking
NIC drivers (`kernel/drivers/network/`) register with the network interface layer (`kernel/net/core/network_interface`); the stack
(ARP, IPv4, DHCP, TCP, `AF_INET` stream sockets) sends and receives only through it and binds to the first interface
with link up. Details and the driver list: [drivers/network.md](drivers/network.md).
NIC interrupts wake the network thread (`kernel/net/core/net.c`), which sleeps until the next interrupt or stack
timer; socket waiters are woken through the kernel services thread (`kernel/core/kernel_services.c`), which only runs
when an interrupt handler asks for it ([drivers/platform.md](drivers/platform.md#kernel-services-thread-kernelcorekernel_servicesc)).
Still needed: per-interface IPv4 configuration + routing table, UDP sockets (for a userspace DNS resolver),
non-blocking sockets + `epoll`, `setsockopt`/`getsockopt`, IPv6, `/sys/class/net` + `SIOCGIF*` for the shell.
Then a network indicator and Wi-Fi/Ethernet settings in the shell.

### Package manager and first-boot essentials
It installs `.deb` packages from Debian repositories (an `ar` + `tar` archive with dependency metadata) into `/usr`.
The OOBE wizard offers essentials: Google Chrome (the official `.deb` from Google), Steam, a media player and an office suite.
The Store app in the shell is a graphical front end for it.

**File formats (owner decision, 2026-12-13): no format of our own.** Programs are Linux ELF files, recognised by
their magic bytes and the execute bit, not by an extension. Windows `.exe` files run through the Game Layer. Packages
are `.deb` and Flatpak (AppImage runs as a plain ELF). Start menu and desktop shortcuts are freedesktop `.desktop` files.
Shared libraries are `.so`. File Explorer shows the name and icon from the `.desktop` file and the type "Application".

### Opening a download and granting access (planned)

Keep the system installer in `distribution/installer/`. It formats disks and installs OcarinaOs.
Opening a downloaded app must never invoke that installer. The proposed app flow has four parts.

1. File Explorer sends the selected file to a userspace app service. Identify the format from the
   opened file, show the publisher if verified, and use that same file for the approved operation.
   Downloading alone never starts a program.
2. The service records an app identity for the current user. Route Linux packages to the package
   manager and Windows installers to Wine with a private prefix per app. Run the installer without
   administrator rights. Publish shortcuts and an uninstall entry only after success.
3. Enforce access in the kernel or the service that owns the resource. Identify the app from the
   caller's credentials, including Wine helpers and child processes. A prefix is storage, not a
   security boundary. A direct device open must respect the same decision as a desktop request.
4. Match the [per-app settings preview](design/settings-privacy-app-mockup.png). Ask on first use,
   offer one-time access, remember Allow or Never per user, app and resource, and show recent use.
   Revocation must stop active capture. Reset returns the app to Ask.

Acceptance test for the first GUI release: install a Linux app and a Windows app, launch each from
Start, allow camera use once in one and deny it in the other. Check the denial from a child process,
relaunch both, reset permissions and uninstall. A failed install must leave no shortcut or grant.
Before this test, finish the writable Wine prefix and `cmd` test (WINE-2), then verify window creation
and input. Track Vulkan and frame times separately for each game and GPU.

### Chrome bring-up checklist (the Linux ABI test target)
`clone`/threads, `futex`, `epoll`, `eventfd`, `memfd_create`, `mmap(MAP_SHARED)` on memfd, `/dev/shm`, `socketpair`,
`sendmsg` with `SCM_RIGHTS` (fd passing), `/proc/self/*`, fontconfig, Wayland compositor, software GL (SwiftShader).
Phase 1 runs it with `--no-sandbox`. Later we implement seccomp-bpf + user namespaces for the real sandbox.

### Anti-cheat (FACEIT, Vanguard, EAC, BattlEye)
Two kinds exist:
- **User-mode anti-cheat with Linux support** (Easy Anti-Cheat, BattlEye). The vendor ships a native Linux library, and
  each game developer turns on Proton support. These games work through our Linux ABI, the same way they work on the Steam Deck.
- **Kernel-driver anti-cheat** (FACEIT AC, Riot Vanguard, some others). These are Windows kernel drivers. They check
  that they run on a genuine, unmodified Windows kernel with Secure Boot and TPM, and they don't support Linux or Wine.
  Faking a Windows kernel to fool them counts as anti-cheat evasion. It would get accounts banned, and we won't build it.
  The only legitimate path is official vendor support. To make that possible, OcarinaOs provides an
  **anti-cheat-friendly platform**:
  - Secure Boot with a signed kernel;
  - TPM 2.0 measured boot and remote attestation;
  - signed kernel modules only;
  - a documented integrity API that a vendor can build an OcarinaOs client on;
  - extra rights for such a client (for example reading other processes' memory to spot cheats) only through an
    explicit, per-app "Anti-cheat" permission that the user grants in Privacy & permissions, never by weakening the
    kernel protections (SEC-2 and the other hardening tickets are what make the platform trustworthy to vendors);
  - the same rule as for every app (owner, 2026-12-13): if the client tries to collect anything it was not granted
    (screenshots, input, files, passwords), it is blocked and the user is notified (privacy alerts, PRIV-1).
  Until a vendor supports OcarinaOs, these games run only on Windows (dual boot, see the setup Disk page).

## License
GPL-2.0-only, like Linux (owner decision, 2026-12-12; see `LICENSE`). Linux kernel drivers (GPLv2-only) can be linked into
the kernel directly. New third-party code must be GPLv2-compatible, which rules out Apache-2.0 and GPLv3-only code in the
kernel. Userspace programs we only ship, such as Chrome or Steam, are separate works and keep their own licenses.

## Resource principles (Linux-class footprint)
- Idle means no work: block on wait queues, `hlt` when idle, the compositor redraws only damaged regions and only on events.
- Memory: demand paging, copy-on-write `fork`, shared libraries mapped once, reclaimable page cache.
- Small kernel: drivers load only for hardware that is present.
