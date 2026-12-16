# OcarinaOs

An experimental x86-64 operating system with its own kernel. The goal is to install and run Linux and Windows apps and games from one desktop, with clear permission prompts. macOS support is a longer-term goal.

## What runs today

The development build boots in QEMU using BIOS or UEFI. It runs Linux ELF programs such as BusyBox and a Windows console application through Wine. Virtual graphics tests cover 2D output, OpenGL ES with virgl and Vulkan with Venus.

**Current focus** — PC and laptop drivers, power management and physical hardware testing. Native AMD, NVIDIA and Intel graphics acceleration and Windows gaming remain unverified.

## Architecture

- **Hardware and kernel** — Device drivers, memory management, scheduling, networking and filesystems.
- **Compatibility** — The Ocarian Linux Compatibility Layer (OLCL) loads ELF binaries and handles Linux system calls. Wine uses this interface for Windows programs.
- **Distribution** — Boot configuration, desktop, installer and system services.

## Try it in QEMU

With the build dependencies, QEMU and OVMF installed, run `make run-uefi` from the repository root.

[Architecture](docs/architecture.md) · [Hardware support](docs/hardware.md) · [Roadmap](docs/roadmap.md)
