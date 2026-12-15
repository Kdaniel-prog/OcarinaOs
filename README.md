![ocarina](https://github.com/user-attachments/assets/e56dd612-76ad-4068-bf7c-84d51a03f6c2)

# OcarinaOs

An operating system with its **own kernel**. The goal is to run **Linux and Windows apps and games** behind a modern,
Windows 11-style desktop, while staying as light on RAM and CPU as Linux.

OcarinaOs is not a Linux distribution. It runs foreign software by implementing the interfaces that software expects:
- **Linux programs**: the Linux syscall ABI.
- **Windows programs**: the Wine/Proton stack on top of that ABI, plus a small native NT personality.

The same idea as WSL1 and FreeBSD's Linux compatibility layer.

## Status
| Area | State |
|------|-------|
| Boot | Limine (BIOS + UEFI), x86_64 higher-half kernel |
| Kernel core | PMM/VMM, heap, EEVDF scheduler, VFS (ramfs, devfs, procfs, ext4 read-write, FAT16/32 read-write) |
| Linux personality | ELF64 static + dynamic, syscalls including threads, futex, fork/exec, signals, epoll/eventfd/timerfd, mmap, AF_UNIX with SCM_RIGHTS, AF_INET; runs static glibc programs and busybox ([docs/linux-abi.md](docs/linux-abi.md)) |
| Windows personality | PE64 loader, basic NT syscalls. Wine runs a console hello.exe through the Linux ABI |
| macOS personality | Mach-O loader, BSD/Mach traps (test level, low priority) |
| Network | Network interface layer; e1000, e1000e, virtio-net, RTL8139 (tested), RTL8111/8168/8125 + I225/I226 (untested); ARP, IPv4, DHCP, TCP (hardware matrix: [docs/hardware.md](docs/hardware.md)) |
| Display | BGA / VirtIO-GPU 2D framebuffer, DRM/KMS `/dev/dri` + virgl 3D (QEMU), userspace compositor, OOBE setup wizard |

Current phase: **H1–H4 – hardware drivers** (platform, USB, storage, audio, Ethernet). The desktop UI comes after the hardware phases.
The full plan, from storage, Linux ABI and Chrome through Steam to Windows games, is in [docs/roadmap.md](docs/roadmap.md).

## Documentation
- [docs/architecture.md](docs/architecture.md): layers and the rules for where code goes
- [docs/ui-design.md](docs/ui-design.md): desktop design system
- [docs/linux-abi.md](docs/linux-abi.md): Linux syscall coverage and known gaps
- [docs/filesystems.md](docs/filesystems.md): VFS, ext4, FAT32, disk mounting
- [docs/roadmap.md](docs/roadmap.md): phases G0, H1–H7, U1–U5
- [docs/research/language-choice.md](docs/research/language-choice.md): C vs Rust

## Build & run
Requirements (Ubuntu / WSL2):
```bash
sudo apt install nasm gcc-x86-64-linux-gnu binutils xorriso qemu-system-x86 ovmf
sudo apt install gcc e2fsprogs   # make test step 6: static glibc test program, mkfs.ext4
```
```bash
make && make iso   # build kernel + userspace, create ocarina.iso
make run           # QEMU, BIOS + BGA 1280x720
make run-uefi      # QEMU, UEFI + VirtIO-GPU (virtio-vga)
make test          # smoke tests: build + BIOS boot + UEFI boot (run after every change)
```

## License
Copyright (C) 2026 Daniel Kiszel.
OcarinaOs is licensed under the **GNU General Public License, version 2 only** (GPL-2.0-only), the same license as the
Linux kernel. See [LICENSE](LICENSE). This means Linux GPU and Wi-Fi drivers can be built into the kernel through the
Linux driver compatibility layer. Bundled third-party parts keep their own compatible licenses: Limine (BSD-2-Clause),
stb_truetype (MIT / public domain).

## Layout

```text
kernel/
  core/ mm/ sched/ vfs/ ipc/ net/ security/   Kernel services
  hal/ include/                               Hardware drivers and boot assets
  compatibility/linux/                        ELF and Linux system calls
  compatibility/windows/                      Small native PE and NT tests
  compatibility/macos/                        Experimental Mach-O and Darwin support
  linux_compatibility/                        Bridge for upstream Linux drivers
distribution/
  boot/                                       Limine entries and service definitions
  userspace/                                  Init, installer, compositor, setup, terminal and tests
  sources.mk userspace.mk image.mk            Program builds and ISO assembly
tools/                                        Host tools, analysis and QEMU tests
third_party/                                  External dependencies
docs/                                         Architecture, roadmap and design previews
```

Run `make`, `make iso`, `make test` and `make analyze` from the repository root.
See [architecture](docs/architecture.md) for the application launch and permission model.
