<div align="center">

<img src="docs/images/logo.png" width="140" alt="OcarinaOs logo">

# OcarinaOs

**An experimental x86-64 operating system with its own kernel, built to run Linux and Windows apps and games
from one modern desktop, while staying as light as Linux.**

[![License: GPL v2](https://img.shields.io/badge/license-GPL--2.0-blue.svg)](LICENSE)
![Architecture: x86-64](https://img.shields.io/badge/arch-x86--64-informational)
![Boot: BIOS and UEFI](https://img.shields.io/badge/boot-BIOS%20%7C%20UEFI-informational)
![Status: experimental](https://img.shields.io/badge/status-experimental-orange)

[Architecture](docs/architecture.md) · [Hardware support](docs/hardware.md) · [Roadmap](docs/roadmap.md) · [Documentation](docs/README.md)

<img src="docs/images/setup-welcome.jpg" width="900" alt="The OcarinaOs setup wizard running in QEMU">

<sub>The setup wizard, captured from a QEMU boot of the current build.</sub>

</div>

## Why

Games and apps already exist for Linux and Windows. OcarinaOs does not ask anyone to port them: its kernel speaks the
**Linux system call ABI**, so unmodified Linux programs run on it, and Windows programs run through **Wine** on top of
that. On top sits a Wayland desktop that is friendly to everyone, with large text by default, everything readable aloud
and clear permission prompts.

```mermaid
flowchart TB
    win["Windows game or app (.exe)"] --> wine["Wine + DXVK / VKD3D"]
    lin["Linux game or app (ELF)"] --> libs["glibc, SDL, Vulkan / OpenGL"]
    wine --> mesa["Mesa (userspace GPU driver)"]
    libs --> mesa
    mesa --> abi
    desktop["OcarinaOs desktop: Wayland compositor, setup, shell"] --> abi
    subgraph kernel["OcarinaOs kernel"]
        abi["Linux ABI: syscalls, /dev/dri, evdev, ALSA, futex, epoll"]
        drivers["Drivers: USB, NVMe, AHCI, HDA, Ethernet, DRM"]
    end
    abi --> drivers
```

## What works today

Everything below is checked automatically in QEMU by `make test` (about 30 boot scenarios). It has not run on physical
hardware yet.

| Area | Status |
|------|--------|
| **Boot** | Limine, BIOS and UEFI, boot splash, safe mode and recovery entries |
| **Kernel** | SMP with an EEVDF scheduler, tickless timers, ACPI through uACPI, APIC and MSI-X, guarded kernel stacks, SMAP |
| **Linux programs** | More than 200 Linux system calls: threads, futex, signals, epoll, io_uring, namespaces, cgroup v2; unmodified glibc programs and BusyBox run |
| **Windows programs** | Unmodified Wine runs a Windows console program |
| **Graphics** | DRM/KMS on `/dev/dri`, OpenGL ES through virgl and Vulkan through Venus with unmodified Mesa |
| **Storage** | NVMe, AHCI, virtio-blk, USB mass storage; ext4 (read and write, journal), FAT, exFAT, NTFS (read) |
| **Devices** | xHCI and USB HID (keyboards, mice, gamepads), Intel HD Audio and ALSA, Ethernet with a full IPv4/IPv6 TCP stack |
| **Desktop** | A Wayland compositor (libwayland, pixman, xkbcommon), our own UI toolkit and the setup wizard |
| **Installer** | Installs onto a disk (GPT, FAT32 ESP, ext4 root) and boots from it |

## Being worked on

- **The setup wizard**: all 14 pages, with installing from the wizard.
- **The desktop**: centred taskbar, Start menu, search, notifications, File Explorer, Settings.
- **Real GPUs**: Linux's DRM core through a driver compatibility layer, then `amdgpu`, `i915`/`xe` and NVIDIA's open modules.
- **Fine-grained kernel locking**, so kernel code runs on every core at once.
- **Sleep and resume, Bluetooth, USB audio and webcams.**

Kernel-level anti-cheat games will not run, the same as on Linux. Details: [roadmap](docs/roadmap.md) and
[backlog](docs/backlog.md).

## Design

The desktop follows these mockups. The setup wizard above is already drawn from them.

<p align="center">
  <img src="docs/design/desktop-mockup.png" width="49%" alt="Desktop mockup">
  <img src="docs/design/start-menu-mockup.png" width="49%" alt="Start menu mockup">
  <img src="docs/design/setup-disk-mockup.png" width="49%" alt="Setup disk page mockup">
  <img src="docs/design/settings-privacy-mockup.png" width="49%" alt="Privacy settings mockup">
</p>

## Build and run

The build runs on Ubuntu 24.04 (native or WSL2). The full list of packages is in [CLAUDE.md](CLAUDE.md#build--test-wsl2-ubuntu-from-windows-via-wslexe).

```bash
make iso          # build the kernel, userspace and ocarina.iso
make run          # QEMU, BIOS boot
make run-uefi     # QEMU, UEFI boot (needs OVMF)
make test         # every boot scenario; must end with ALL TESTS PASSED
```

## Repository layout

| Path | What |
|------|------|
| [`kernel/`](kernel) | The kernel: CPU and platform, memory, scheduler, drivers, filesystems, network, Linux and Windows personalities |
| [`distribution/`](distribution) | Boot configuration, init and services, the desktop (compositor, toolkit, setup wizard), the installer |
| [`tools/`](tools) | Host tools and the test suite |
| [`docs/`](docs) | Architecture, drivers, design mockups, roadmap |

## Licence and credits

OcarinaOs is licensed under the [GNU General Public License v2](LICENSE). Third-party components (Limine, uACPI,
Wayland, pixman, FreeType, HarfBuzz, the Inter font, Fluent UI System Icons and others) keep their own licences;
see [CREDITS.md](CREDITS.md).
