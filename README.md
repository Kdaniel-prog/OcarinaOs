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
    subgraph apps["Applications"]
        direction LR
        pe["Windows programs (PE)"]
        elf["Linux programs (ELF)"]
        macho["macOS programs (Mach-O)"]
    end
    subgraph user["Userspace"]
        direction LR
        wine["Wine: Win32 in userspace<br/>DXVK / VKD3D: DirectX to Vulkan"]
        darling["Darling (planned)<br/>Mach-O loader · Darwin libraries<br/>darlingserver: Mach IPC"]
        libs["glibc · SDL"]
        mesa["Mesa: Vulkan and OpenGL<br/>libdrm"]
        desktop["Ocarina desktop<br/>Wayland compositor · setup · shell"]
    end
    subgraph kernel["OcarinaOs kernel"]
        direction LR
        abi["Linux system call ABI<br/>processes · threads · memory · futex · epoll · VFS · IPC · networking"]
        devices["Device interfaces<br/>DRM/KMS · evdev · ALSA"]
        drivers["Drivers<br/>GPU · storage · USB · audio · network"]
    end
    hardware["Hardware"]
    pe --> wine --> libs
    elf --> libs
    macho -.-> darling -.-> abi
    libs --> mesa
    libs --> abi
    mesa -- "libdrm ioctls" --> devices
    desktop --> abi
    desktop --> devices
    abi --> drivers
    devices --> drivers
    drivers --> hardware
```

Wine is not a Windows kernel: it implements the Windows API in userspace on top of the Linux system calls, so the
kernel's Linux ABI (processes, memory, synchronization, files, ioctls) decides how well Windows programs run too.
macOS programs are planned the same way: Darling loads Mach-O binaries and provides the Darwin libraries in userspace,
its `darlingserver` emulates Mach IPC, and everything runs on the Linux system calls (dashed: not there yet). Native GPU drivers for AMD, Intel and NVIDIA are not done yet; today 3D runs on virtual GPUs in QEMU.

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

## Learn more

[Architecture](docs/architecture.md) · [Hardware](docs/hardware.md) · [Roadmap](docs/roadmap.md) · [Security](SECURITY.md) · [All docs](docs/README.md) · [Credits](CREDITS.md)

<sub>GPL-2.0. It runs in QEMU today; physical PCs and native GPU drivers come next.</sub>
