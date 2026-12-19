<div align="center">

<img src="docs/images/logo.png" width="120" alt="OcarinaOs logo">

# OcarinaOs

**An operating system with its own kernel, built for Linux ABI compatibility and growing app compatibility:
Linux programs run on it directly, Windows programs through Wine.**

[![License: GPL v2](https://img.shields.io/badge/license-GPL--2.0-blue.svg)](LICENSE)
![x86-64](https://img.shields.io/badge/arch-x86--64-informational)
![BIOS and UEFI](https://img.shields.io/badge/boot-BIOS%20%7C%20UEFI-informational)
![In development](https://img.shields.io/badge/status-in%20development-yellow)

<img src="docs/images/setup-welcome.jpg" width="880" alt="The OcarinaOs setup wizard">

<sub>The setup wizard in QEMU, from the current build.</sub>

</div>

## Highlights

|   |   |
|---|---|
| 🐧 **Runs Linux programs** | 200+ Linux system calls, unmodified glibc programs |
| 🪟 **Runs Windows programs** | through unmodified Wine |
| 🎮 **Built for games** | Vulkan and OpenGL through Mesa, gamepads |
| 🪶 **Light** | tickless, no busy loops: an idle PC stays idle |
| 👀 **Easy to use** | large text by default, setup works with the keyboard alone |
| 🧪 **Tested** | about 30 QEMU boot scenarios on every change |

## How it fits together

```mermaid
flowchart TB
    subgraph applications["Applications"]
        direction LR
        elf["Linux ELF"]
        pe["Windows PE"]
        macho["macOS Mach-O"]
    end
    subgraph compatibility["Compatibility"]
        direction LR
        linuxuser["Linux userspace<br/>glibc · musl · SDL"]
        wine["Wine<br/>Win32 and NT APIs on a Unix layer"]
        darling["Darling (long-term goal)<br/>Mach-O loader · Darwin · Mach IPC"]
    end
    subgraph graphics["Graphics userspace"]
        direction LR
        dxvk["DXVK / VKD3D<br/>DirectX to Vulkan"]
        mesa["Mesa<br/>Vulkan · OpenGL"]
        libdrm["libdrm"]
    end
    desktop["Desktop<br/>Wayland compositor · shell · setup"]
    subgraph kernel["OcarinaOs kernel"]
        direction TB
        subgraph interfaces["Kernel interfaces"]
            direction LR
            syscalls["Linux system calls<br/>VFS · IPC · futex · epoll · mmap"]
            devices["Device files<br/>DRM/KMS · evdev · ALSA"]
        end
        core["Kernel core<br/>scheduler · memory · processes · networking · security"]
        drivers["Drivers<br/>GPU · USB · NVMe · AHCI · audio · Ethernet"]
    end
    hardware["Hardware<br/>AMD · Intel · NVIDIA · storage · peripherals"]
    elf --> linuxuser --> syscalls
    pe --> wine --> syscalls
    macho -.-> darling -.-> syscalls
    wine -- "DirectX" --> dxvk -- "Vulkan" --> mesa
    linuxuser -- "Vulkan / OpenGL" --> mesa
    mesa --> libdrm -- "DRM ioctls" --> devices
    desktop --> syscalls
    desktop --> devices
    syscalls --> core
    devices --> drivers
    core --> drivers
    drivers --> hardware
```

- **Linux programs** call the kernel's Linux system calls directly, with whichever C library they were built with.
- **Windows programs** run on Wine, which implements the Win32 and NT APIs in userspace on top of the Linux system
  calls. Wine is not a Windows kernel, so the kernel's Linux ABI (processes, memory, synchronization, files, ioctls)
  decides how well they run. DirectX goes through DXVK or VKD3D to Vulkan.
- **Graphics** always runs in userspace in Mesa, which talks to the kernel's DRM driver through libdrm ioctls. Native
  drivers for AMD, Intel and NVIDIA GPUs are not done yet; today 3D runs on virtual GPUs in QEMU.
- **macOS programs** are a separate, long-term goal through Darling (dashed: not there yet).

## The desktop being built

<p align="center">
  <img src="docs/design/desktop-mockup.png" width="49%" alt="Desktop">
  <img src="docs/design/start-menu-mockup.png" width="49%" alt="Start menu">
</p>

## Try it

```bash
make run-uefi     # build and boot in QEMU
make test         # run every boot scenario
```

Build on Ubuntu 24.04 or WSL2; the package list is in [CLAUDE.md](CLAUDE.md#build--test-wsl2-ubuntu-from-windows-via-wslexe).

## Contributing

Bug reports, hardware reports and pull requests are welcome: see [CONTRIBUTING.md](CONTRIBUTING.md) and the [code of conduct](CODE_OF_CONDUCT.md).

## Learn more

[Architecture](docs/architecture.md) · [Hardware](docs/hardware.md) · [Roadmap](docs/roadmap.md) · [Security](SECURITY.md) · [All docs](docs/README.md) · [Credits](CREDITS.md)

<sub>GPL-2.0. It runs in QEMU today; physical PCs and native GPU drivers come next.</sub>
