# OcarinaOs

OcarinaOs is an experimental x86-64 operating system with its own kernel. The goal is to run Linux and Windows apps and games on one desktop, with simple installation and clear permission prompts. macOS support is a longer-term goal.

## Architecture

The Ocarian Linux Compatibility Layer (OLCL) loads Linux ELF programs and handles their system calls. Wine uses the same layer to run Windows executables.

```text
Desktop, compositor and system services
  Linux apps         Windows apps
      │                   │
      │                  Wine
      └─────────┬─────────┘
         Linux ABI (OLCL)
                │
         Ocarina kernel
  Memory, scheduling, VFS, drivers
                │
           x86-64 PC
```

## Current progress

These results come from the development build in QEMU. The public source snapshot may lag behind.

| Area | Verified so far |
| --- | --- |
| System | BIOS and UEFI boot, graphical setup, ext4 and FAT storage |
| Linux | Static and dynamically linked ELF programs, including BusyBox |
| Windows | Wine runs a Windows console program |
| Graphics | VirtIO-GPU 2D, OpenGL ES via virgl and Vulkan via Venus |

**The next milestone** is native GPU acceleration on AMD Radeon, NVIDIA and Intel laptop graphics. Physical GPU support and Windows game compatibility remain unverified.

## Try it in QEMU

With the build tools, QEMU and OVMF installed, run `make run-uefi` from the repository root.
