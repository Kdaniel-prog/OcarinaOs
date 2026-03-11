# OcarinaOs

A hybrid kernel OS that natively runs **Linux (ELF)** and **Windows (PE)** binaries from a single kernel — no emulation, no virtual machines.

---

## Architecture

```
User Space
  ├── Linux Programs  (ELF)  →  libc / glibc
  ├── Windows Programs (PE)  →  ntdll.dll / kernel32
  └── macOS Programs (Mach-O) → libSystem (Phase 6)

Subsystem Interface Layer
  ├── Linux Personality   – ELF loader, ~350 Linux syscalls, signals, /proc, /dev
  ├── Windows Personality – PE loader, ~450 NT syscalls, Win32, Registry
  └── macOS Personality   – Mach-O loader, Mach/BSD syscalls (Phase 6)

Common Kernel Core
  ├── Unified Scheduler   (round-robin → CFS + NT Priority Classes)
  ├── Memory Manager      (PMM bitmap + VMM 4-level paging + dual heap)
  ├── VFS Layer           (ext4, NTFS, FAT32, procfs, Registry as VFS node)
  └── IPC Bridge          (POSIX fd ↔ HANDLE, signal ↔ APC, mmap ↔ MapView)

HAL – Hardware Abstraction Layer
  └── x86_64 | UEFI/Limine | IDT | PIC | PIT | SMP (planned)
```

---

## Phase Status

| # | Phase | Status |
|---|-------|--------|
| 1 | UEFI bootloader (Limine), serial output, PMM | ✅ Done |
| 2 | VMM, IDT, PIT, Scheduler, GDT/TSS | ✅ Done |
| 3 | Linux Personality: ELF loader, ~35 Linux syscalls, SYSCALL/SYSRET | ✅ Done |
| 4 | Windows Personality: PE loader, NT syscall routing, basic NT syscalls | ✅ Done |
| 5 | VFS layer, IPC Bridge, ramfs, devfs, procfs, NtCreateFile/NtReadFile | ✅ Done |
| 6 | macOS Personality: Mach-O loader, Mach/BSD syscalls | ✅ Done |
| 7 | Framebuffer display, 8x8 text console, boot banner, color output | ✅ Done |
| 7b | Audio subsystem, GPU/display driver, Wayland compositor | ⏳ Pending |
| 8 | App permission system (macOS-style user prompts), signed driver model | ⏳ Pending |
| 9 | Anti-cheat compatibility (Secure Boot attestation, signed kernel modules) | ⏳ Pending |
| 10 | Modern desktop GUI, app store, dev tools (compiler, editor, terminal) | ⏳ Pending |

---

## What Is Working (confirmed in QEMU)

- **Limine bootloader** — UEFI + BIOS, loads kernel ELF
- **Serial output** — COM1, used as debug console
- **PMM** — bitmap allocator, detects free pages from Limine memory map
- **VMM** — 4-level x86_64 paging, kernel pagemap, HHDM
- **GDT** — ring-0 + ring-3 segments, 64-bit TSS
- **IDT** — 256 entries, PIC remapped (IRQ0 → vector 32)
- **PIT** — ~100 Hz timer, fires IRQ0 via raw NASM handler
- **Scheduler** — round-robin, dual-personality process structs, NASM context switch
- **SYSCALL/SYSRET** — MSR setup, `swapgs`-based kernel stack switch, dispatch table
- **ELF64 loader** — parses PT_LOAD segments, maps into user pagemap
- **Linux syscalls** — `write`, `read`, `mmap`, `brk`, `exit`, `arch_prctl`, `uname`, and ~30 more
- **Linux userspace** — static ELF (`userspace/hello`) prints via `write(1,...)` syscall and exits
- **PE64 loader** — parses IMAGE_DOS_HEADER / IMAGE_NT_HEADERS64, maps sections with correct permissions
- **NT syscall routing** — `syscall_dispatch` routes to `nt_dispatch` when personality == PERSONALITY_WINDOWS
- **NT syscalls** — `NtWriteFile` (0x08), `NtTerminateProcess` (0x2C), `NtClose` (0x0F) implemented
- **Windows userspace** — static PE64 (`userspace/wintest.exe`) prints via NtWriteFile and exits via NtTerminateProcess
- **Triple-personality scheduler** — Linux, Windows, and macOS processes run concurrently in the same scheduler
- **Mach-O loader** — validates magic/CPU type, maps LC_SEGMENT_64 with correct RX/RW/NX permissions
- **Mach/BSD syscall dispatch** — BSD table (512 entries) + Mach trap table (32 entries, negative nr); implements write(4), exit(1), read(3), getpid(20), open(5), close(6), mach_task_self(-28), mach_thread_self(-27), mach_msg(-31)
- **macOS userspace** — static Mach-O flat binary (`userspace/mactest`) prints via BSD write(1,...) and exits
- **VFS layer** — abstract vnode/ops interface, mount table, path resolution
- **ramfs** — in-memory filesystem at `/`, hosts `/dev` and `/proc` directories
- **devfs** — `/dev/null`, `/dev/zero`, `/dev/serial` character devices
- **procfs** — `/proc/version`, `/proc/self/status` virtual files
- **IPC bridge** — `ipc_fd_to_handle` / `ipc_handle_to_fd`, shared vnode-backed file objects
- **NtCreateFile / NtReadFile** — Windows syscalls wired to VFS layer
- **sys_open / sys_openat** — Linux syscalls wired to VFS (open returns real fd backed by vnode)
- **Framebuffer console** — Limine-provided 32bpp linear framebuffer; 8×8 bitmap font, color support, scroll, cursor
- **Boot banner** — cyan header "OcarinaOs v0.7" drawn before kernel messages; all `serial_puts` output mirrored to screen
- **Color scheme** — dark navy bg (0x0E0E1A), light grey fg, cyan/green/yellow/red highlights

---

## Directory Structure

```
OcarinaOs/
├── boot/                   – Limine config
├── hal/                    – Hardware Abstraction Layer
│   ├── serial.c/h          – COM1 debug output (mirrors to framebuffer via fb_putc)
│   ├── fb.c/h              – 32bpp framebuffer text console, 8×8 font, color, scroll
│   ├── idt.c/h             – IDT + PIC remap
│   ├── irq.asm             – Raw NASM IRQ handlers (timer)
│   ├── pit.c/h             – PIT 100 Hz timer
│   ├── gdt.c/h             – GDT with ring-3 segments + TSS
│   ├── syscall.asm         – SYSCALL entry stub + linux_enter_userspace
│   ├── per_cpu.h           – Per-CPU data (user/kernel RSP for syscall)
│   └── limine_requests.c/h – Limine protocol requests
├── kernel/
│   ├── core/main.c         – kmain: init sequence, linux_exec
│   ├── mm/
│   │   ├── pmm.c/h         – Physical page bitmap allocator
│   │   └── vmm.c/h         – Virtual memory, 4-level paging
│   ├── sched/
│   │   ├── process.h       – PCB + TCB + personality_t
│   │   ├── sched.c/h       – Round-robin scheduler
│   │   └── context_switch.asm – Callee-saved context switch
│   ├── linux/
│   │   ├── elf.h           – ELF64 type definitions
│   │   ├── elf_loader.c/h  – ELF64 parser + loader
│   │   ├── fd.c/h          – File descriptor table
│   │   ├── syscall.c/h     – MSR setup + syscall dispatch (routes by personality)
│   │   └── syscalls.c      – ~35 Linux syscall implementations
│   ├── windows/
│   │   ├── pe.h            – PE32+ type definitions (DOS/COFF/Optional/Section headers)
│   │   ├── pe_loader.c/h   – PE64 section loader
│   │   ├── handle.c/h      – NT HANDLE table
│   │   ├── nt_syscall.c/h  – NT syscall table + nt_dispatch
│   │   └── nt_syscalls.c   – NtWriteFile, NtTerminateProcess, NtCreateFile, NtReadFile, NtClose
│   ├── vfs/
│   │   ├── vfs.c/h         – VFS core: vnode, mount table, path resolution
│   │   ├── ramfs.c/h       – In-memory filesystem (root /, hosts /dev and /proc)
│   │   ├── devfs.c/h       – /dev/null, /dev/zero, /dev/serial
│   │   └── procfs.c/h      – /proc/version, /proc/self/status
│   ├── ipc/
│   │   └── ipc_bridge.c/h  – fd ↔ HANDLE translation, shared vnode file objects
│   └── macos/
│       ├── macho.h         – Mach-O 64-bit type definitions
│       ├── macho_loader.c/h – Mach-O binary loader (LC_SEGMENT_64, LC_UNIXTHREAD, LC_MAIN)
│       ├── mach_syscall.c/h – BSD + Mach trap dispatch tables and implementations
│       └── (mach_msg.c)    – Mach IPC stub (planned)
├── userspace/
│   ├── hello.asm           – Static test ELF (Linux: write + exit)
│   ├── wintest.asm         – Static test PE64 (Windows: NtWriteFile + NtTerminateProcess)
│   └── mactest.asm         – Static test Mach-O flat binary (macOS: BSD write + exit)
├── tools/limine/            – Limine binaries
├── kernel/linker.ld         – Higher-half kernel linker script
└── Makefile
```

---

## Build & Run

**Requirements (WSL2 / Linux):**
```
sudo apt install nasm x86_64-linux-gnu-gcc binutils xorriso
```

**Build:**
```bash
# In WSL2
cd /mnt/c/Projects/OcarinaOs
make clean && make && make iso
```

**Run (PowerShell on Windows):**
```powershell
& "C:\Program Files\qemu\qemu-system-x86_64.exe" `
    -cdrom "C:\Projects\OcarinaOs\ocarina.iso" `
    -m 256M -serial stdio -no-reboot -no-shutdown
```

---

## Tech Stack

| Component | Language / Tool |
|-----------|----------------|
| Boot stub, HAL assembly | NASM (elf64) |
| Kernel core | C11 (x86_64-linux-gnu-gcc) |
| Personality layers | C (Rust planned) |
| Userspace runtimes | C / Assembly |
| Build system | GNU Make |
| Bootloader | Limine (UEFI + BIOS) |

---

## Final Vision

OcarinaOs aims to be a full modern OS that:

- **Runs Linux, Windows, and macOS apps natively** — no VM, no compatibility layer overhead
- **Linux/macOS-style terminal** — bash/zsh compatible, POSIX commands work out of the box
- **Server mode** — headless, run from command line like Linux (SSH, containers, services)
- **Desktop mode** — modern GUI, Wayland-based compositor, app launcher
- **Gaming** — LoL, CS2, Steam games run natively; anti-cheat works via signed driver model + Secure Boot attestation
- **App permission system** — macOS-style popup ("App X wants to access your camera") for every resource
- **Security** — signed kernel modules, Secure Boot, capability-based permissions, sandboxed apps
- **Audio/Video** — PipeWire-compatible audio stack, hardware-accelerated GPU
- **Dev tools** — C/C++/Python/Rust compiler support, code editor, terminal emulator
- **Music** — Spotify-compatible audio playback, DAW support

The AI-assisted development model (coding with Claude) is the core strategy to reduce the thousands of lines of human-error-prone kernel code by continuously reviewing, testing, and refactoring incrementally.

---

## Developer Commands (Claude Skillset)

Project-local Claude commands are in `.claude/commands/`:

| Command | Description |
|---------|-------------|
| `/build` | Build kernel + ISO via WSL2 |
| `/run` | Run ISO in QEMU |
| `/test` | Build + run smoke test |
| `/status` | Show current phase and what's implemented |
| `/phase5` | Guide for implementing Phase 5 (VFS, IPC, drivers) |
| `/phase6` | Guide for implementing Phase 6 (macOS personality) |

---

## References

- [Limine Boot Protocol](https://github.com/limine-bootloader/limine)
- [OSDev Wiki](https://wiki.osdev.org)
- [Linux kernel source](https://github.com/torvalds/linux) – syscall ABI reference
- [ReactOS](https://github.com/reactos/reactos) – NT implementation reference
- [WSL1 architecture](https://learn.microsoft.com/en-us/archive/blogs/wsl/) – dual-personality precedent
- Mach microkernel design papers
